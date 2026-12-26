/* SPDX-License-Identifier: MIT */
// The word stream of a command buffer (WordStream, UploadArena::words, ArenaWords, WordSteps) and the scratch
// memory its passes are encoded with (EncodeScratch); included by DirectRenderTests.cpp.

namespace {
namespace streams {

using namespace upload_arena_detail;
namespace d = piano::a830::render::detail;

struct DeviceFixture {
    std::shared_ptr<RetryTransport> io = std::make_shared<RetryTransport>();
    std::shared_ptr<d::Device> device = std::make_shared<d::Device>(io, render_aperture);
};

void count_up(d::ArenaWords& words, uint32_t count)
{
    for (uint32_t i = uint32_t(words.size()); i < count; ++i)
        words.push(i);
}
bool counted_up(std::span<const uint32_t> words, size_t count)
{
    for (size_t i = 0; i < words.size(); ++i)
        if (words[i] != i)
            return false;
    return words.size() == count;
}

// IBs follow each other in one BO. One that outgrows it moves with its words, and the BO it leaves is kept and
// charged only if an earlier IB is in it.
void words_stay_in_place()
{
    DeviceFixture f;
    uint64_t kept = 0;
    {
        d::UploadArena arena(f.device, 4096);
        uint64_t first = 0;
        std::shared_ptr<d::Allocation> bo;
        {
            d::ArenaWords words(*f.device, arena, 20);
            count_up(words, 20);
            first = words.address();
            bo = words.bo();
            require(first == bo->address && words.words().data() == reinterpret_cast<const uint32_t*>(bo->cpu),
                    "command stream: the words are written where the GPU reads them");
            words.close();
        }
        {
            d::ArenaWords abandoned(*f.device, arena, 20);
            count_up(abandoned, 20);
        }
        {
            d::ArenaWords words(*f.device, arena, 20);
            require(words.bo() == bo && words.address() == first + 128,
                    "command stream: the next IB follows, and an abandoned one leaves no words");
            words.close(256);
        }
        const auto room = uint32_t(bo->mapped / sizeof(uint32_t));
        d::ArenaWords words(*f.device, arena, 20);
        require(words.bo() == bo && words.address() == first + 384, "command stream: close() keeps the bytes behind an IB");
        count_up(words, room);
        require(words.bo() != bo && words.address() == words.bo()->address && counted_up(words.words(), room),
                "command stream: an IB that outgrows its BO moves whole");
        words.close();
        kept = bo->mapped + words.bo()->mapped;
        require(arena.claim() == kept, "command stream: both BOs hold IBs and are charged");
    }
    require(f.device->transient_pool_bytes == kept, "command stream: both BOs go back to the pool");
    {
        d::UploadArena arena(f.device, 4096);
        d::ArenaWords words(*f.device, arena, 1);
        const auto first = words.bo().get();
        count_up(words, uint32_t(words.bo()->mapped / sizeof(uint32_t)) + 1);
        words.close();
        require(words.bo().get() != first && arena.bos.size() == 1 && arena.claim() == words.bo()->mapped,
                "command stream: a BO that no IB is left in is neither held nor charged");
    }
}

// A command buffer starts with the BO the last two of its kind would have needed, so that nothing moves; one large
// command buffer among small ones teaches nothing.
void first_bo_has_the_learned_size()
{
    d::WordSteps steps;
    const auto kind = d::WordSteps::kind(1000);
    steps.learn(kind, 70000);
    require(!steps.first(kind), "command stream: one command buffer is not a habit");
    steps.learn(kind, 9000);
    require(steps.first(kind) == 9000, "command stream: the smaller of the last two");
    steps.learn(kind, 70000);
    require(steps.first(kind) == 9000 && !steps.first(d::WordSteps::kind(1u << 20)),
            "command stream: each kind has its own size");

    DeviceFixture f;
    const auto bos = [&] {
        d::UploadArena arena(f.device, 4096);
        for (unsigned ib = 0; ib < 9; ++ib) {
            d::ArenaWords words(*f.device, arena, 100);
            count_up(words, 5000);
            words.close();
        }
        return arena.bos.size();
    };
    const auto first = bos();
    bos();
    require(first > 1 && bos() == 1, "command stream: the third command buffer needs one BO");
}

// Every pass of a command buffer adds its words to the one BO: no pass takes a BO of its own.
void passes_share_the_stream(std::span<const uint8_t> library)
{
    auto io = std::make_shared<RetryTransport>();
    DirectRenderEngine engine(io, render_aperture);
    const auto panel = make_panel(engine, library);
    uint64_t taken[2]{};
    for (const unsigned passes : {4u, 40u}) {
        command_buffers(engine, panel, passes, 3);
        const auto before = engine.batch_stats().transient_allocs;
        auto completion = command_buffer();
        RenderResidencyScope scope({}, completion);
        const uint32_t* end = nullptr;
        for (unsigned i = 0; i < passes; ++i) {
            const auto commands = engine.encode(pass_encoder(engine, panel, i));
            const auto& stream = commands.streams().front();
            require(stream.rendering.data() > end && stream.primary.data() >= stream.rendering.data() + stream.rendering.size(),
                    "command stream: the passes' words follow each other");
            require(!(uintptr_t(stream.rendering.data()) % d::ArenaWords::alignment) &&
                    !(uintptr_t(stream.primary.data()) % d::ArenaWords::alignment), "command stream: an IB is aligned");
            end = stream.primary.data() + stream.primary.size();
            engine.submit_pipelined(commands);
        }
        engine.drain();
        taken[passes == 40] = engine.batch_stats().transient_allocs - before;
    }
    require(taken[0] == taken[1], "command stream: forty passes take as many BOs as four: " + std::to_string(taken[0]) +
                                      " and " + std::to_string(taken[1]));
    require(io->mock.violations().empty(), "command stream: every pass retires intact");
}

// Between two passes with the same attachments in one job the cache synchronization is a NOP. That is written into the
// primaries at submission, and a later submission without the neighbour writes it back.
void batch_headers_are_written_per_submission(std::span<const uint8_t> library)
{
    auto io = std::make_shared<RetryTransport>();
    DirectRenderEngine engine(io, render_aperture);
    const auto panel = make_panel(engine, library);
    auto elsewhere = panel;
    elsewhere.target = engine.allocate(64 * 256);
    const auto changed = [](std::span<const uint32_t> now, std::span<const uint32_t> then) {
        size_t words = 0;
        for (size_t i = 0; i < now.size(); ++i)
            words += now[i] != then[i];
        return words;
    };
    for (const bool same_target : {true, false}) {
        const std::array passes{engine.encode(pass_encoder(engine, panel, 1)),
                                engine.encode(pass_encoder(engine, same_target ? panel : elsewhere, 2))};
        std::array<std::vector<uint32_t>, 2> alone;
        for (size_t i = 0; i < 2; ++i) {
            engine.submit(passes[i]);
            alone[i] = copied(passes[i].streams().front().primary);
        }
        const auto jobs = io->submits;
        for (const auto& pass : passes)
            engine.submit_pipelined(pass);
        engine.drain();
        require(io->submits == jobs + 1, "command stream: both passes are in one job");
        for (size_t i = 0; i < 2; ++i)
            require(changed(passes[i].streams().front().primary, alone[i]) == size_t(same_target),
                    "command stream: one header per pass is a NOP, between equal attachments only");
        for (size_t i = 0; i < 2; ++i) {
            engine.submit(passes[i]);
            require(!changed(passes[i].streams().front().primary, alone[i]),
                    "command stream: a pass that is alone again synchronizes again");
        }
    }
    require(io->mock.violations().empty(), "command stream: every submission retires intact");
}

struct ScratchFixture : StateBlockFixture {
    explicit ScratchFixture(std::span<const uint8_t> library) : StateBlockFixture(library)
    {
        plain = engine.create_render_pipeline(solid());
        auto descriptor = ::pipeline(library, "quad_vs", "textured_fs", rop::PixelFormat::BGRA8Unorm);
        descriptor.blend.attachments[0].blending_enabled = true;
        textured = engine.create_render_pipeline(descriptor);
    }
    // Many draws that set what a plain draw leaves alone: a texture, which is the target in every other draw, a
    // scissor, instances.
    RenderCommands crowded(unsigned draws, const RenderBuffer& image)
    {
        RenderEncoder encoder(pass(Mode::Sysmem));
        encoder.set_pipeline(textured);
        encoder.vertex().buffers[0] = {vertices};
        encoder.vertex().buffers[1] = {uniforms};
        encoder.fragment().buffers[4] = {uniforms};
        const auto layout = tex::TextureLayout::create({.width = 16, .height = 4});
        encoder.fragment().samplers[0] = tex::SamplerSpec{};
        for (int i = 0; i < int(draws); ++i) {
            encoder.set_texture(RenderStage::Fragment, 0, SampledTexture{{i % 2 ? image : target}, layout, {}});
            encoder.state().scissor = rop::ScissorRect{i, i, 64, 64};
            encoder.draw({.vertex_count = 3, .instance_count = 1 + uint32_t(i) % 3});
        }
        return engine.encode(encoder);
    }
    RenderCommands few(Mode mode)
    {
        RenderEncoder encoder(pass(mode));
        draw(encoder, plain);
        draw(encoder, plain, 2);
        return engine.encode(encoder);
    }
    RenderPipeline plain, textured;
};

// A pass that is encoded with the scratch memory of a larger one gives the same words, and the scratch memory keeps
// nothing that the larger pass used.
void scratch_is_reset(std::span<const uint8_t> library)
{
    for (const auto mode : {Mode::Sysmem, Mode::Gmem}) {
        ScratchFixture used(library), fresh(library);
        for (unsigned i = 0; i < 3; ++i) // the size of the word BO is learned
            for (auto* f : {&used, &fresh})
                f->submit(f->few(mode));
        // The passes are equal, so once the pools have what one needs only a kept buffer could change the count.
        uint64_t live[2]{};
        for (unsigned i = 0; i < 6; ++i) {
            {
                const auto image = used.engine.allocate(1u << 20);
                used.submit(used.crowded(200, image)); // more draws than the scratch memory keeps
            }
            used.engine.drain();
            live[i % 2] = used.transport->stats().live_bos;
        }
        const auto image = used.engine.allocate(1u << 20);
        require(live[0] == live[1] && used.transport->stats().live_bos == live[0] + 1,
                "command stream: the scratch memory holds no buffer of a pass");
        const auto a = used.few(mode), b = fresh.few(mode);
        const auto &x = a.streams().front(), &y = b.streams().front();
        require(a.draw_count() == 2 && x.manifest_entries == y.manifest_entries && x.pinned_objects == y.pinned_objects,
                "command stream: the surfaces and pins of the pass itself");
        for (const auto& [got, want] : {std::pair(x.binning, y.binning), std::pair(x.rendering, y.rendering)}) {
            const auto p = packets(got), q = packets(want);
            require(p.size() == q.size() && std::ranges::equal(p, q, [](const auto& m, const auto& n) {
                return m.id == n.id && m.register_write == n.register_write && m.payload.size() == n.payload.size();
            }), "command stream: the same packets with used scratch memory");
        }
        used.submit(a);
        fresh.submit(b);
    }
}

} // namespace streams

void command_stream(std::span<const uint8_t> library)
{
    streams::words_stay_in_place();
    streams::first_bo_has_the_learned_size();
    streams::passes_share_the_stream(library);
    streams::batch_headers_are_written_per_submission(library);
    streams::scratch_is_reset(library);
}

} // namespace
