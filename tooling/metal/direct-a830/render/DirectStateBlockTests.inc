/* SPDX-License-Identifier: MIT */
// The finished register blocks of a pipeline's draws (FinishedStates in PipelinePrograms, StateBlock;
// included by DirectRenderTests.cpp): built once, right for every draw that finds them, independent of
// where shader memory is, and gone from what a job needs once the stream is encoded.

namespace {

uint64_t blocks_built(const std::function<void()>& work)
{
    const auto before = encode_stats().state_blocks_built;
    work();
    return encode_stats().state_blocks_built - before;
}

struct StateBlockFixture : Fixture {
    explicit StateBlockFixture(std::span<const uint8_t> library) : library(library) {}

    PipelineDescriptor solid() const
    {
        return ::pipeline(library, "quad_vs", "ca_solid_fs", rop::PixelFormat::BGRA8Unorm);
    }
    // Large enough for several tiles: a GMEM pass has a binning stream.
    static constexpr uint32_t width = 2048, height = 1536, pitch = 4 * width;
    RenderPass pass(Mode mode, RenderBuffer to = {})
    {
        RenderPass result{.width = width, .height = height, .mode = mode};
        result.colors[0] = color(to ? to : target, pitch);
        return result;
    }
    void draw(RenderEncoder& encoder, const RenderPipeline& program, float bias = 0) const
    {
        encoder.set_pipeline(program);
        encoder.vertex().buffers[0] = {vertices};
        encoder.vertex().buffers[1] = {uniforms};
        encoder.fragment().buffers[4] = {uniforms};
        encoder.state().rasterizer.depth_bias_enabled = bias != 0;
        encoder.state().rasterizer.depth_bias = bias;
        encoder.draw({.vertex_count = 3, .instance_count = 1});
    }

    std::span<const uint8_t> library;
    RenderBuffer uniforms = buffer(engine, std::array<float, 4>{});
    RenderBuffer target = engine.allocate(uint64_t(pitch) * height);
};

// The second and every later pass with the same pipelines and states builds nothing; a new state builds
// itself only, and pipelines with the same shaders share what is equal.
void state_blocks_are_built_once(std::span<const uint8_t> library)
{
    for (const auto mode : {Mode::Sysmem, Mode::Gmem}) {
        StateBlockFixture f(library);
        const auto program = f.engine.create_render_pipeline(f.solid());
        auto blended = f.solid();
        blended.blend.attachments[0].blending_enabled = true;
        const auto blend = f.engine.create_render_pipeline(blended);
        const uint64_t children = mode == Mode::Gmem ? 2 : 1;
        const auto frame = [&](float bias) {
            return blocks_built([&] {
                RenderEncoder encoder(f.pass(mode));
                f.draw(encoder, program);
                f.draw(encoder, blend);
                f.draw(encoder, program, bias);
                const auto commands = f.engine.encode(encoder);
                require(commands.streams().front().binning.empty() == (children == 1), "state blocks: the children");
                f.submit(commands);
            });
        };
        const auto first = frame(0);
        // Per child: the pipeline, the vertex layout, and the ROP state without and with blending.
        require(first == 4 * children, "state blocks: the first pass builds " + std::to_string(first));
        for (int i = 0; i < 3; ++i)
            require(frame(0) == 0, "state blocks: a later pass builds none");
        require(frame(2) == children, "state blocks: a new depth bias is one ROP state per child");
        require(frame(2) == 0 && frame(0) == 0, "state blocks: both are kept");
    }
}

// A pipeline drawn in every kind of pass finds the block of this kind: its registers are those that an engine
// without any block writes.
void state_blocks_are_told_apart(std::span<const uint8_t> library)
{
    struct Kind {
        const char* name;
        Mode mode;
        bool primitive_restart, provoking_vertex_last;
        unsigned layout;
    };
    constexpr std::array kinds{
        Kind{"sysmem", Mode::Sysmem, false, false, 0}, Kind{"gmem", Mode::Gmem, false, false, 0},
        Kind{"sysmem restart", Mode::Sysmem, true, false, 0}, Kind{"gmem restart", Mode::Gmem, true, false, 0},
        Kind{"provoking last", Mode::Sysmem, false, true, 0}, Kind{"gmem provoking last", Mode::Gmem, false, true, 0},
        Kind{"other format", Mode::Sysmem, false, false, 1}, Kind{"gmem other format", Mode::Gmem, false, false, 1},
        Kind{"other step", Mode::Sysmem, false, false, 2}, Kind{"gmem other step", Mode::Gmem, false, false, 2},
        // Without a fragment function both streams of a GMEM pass draw with equal ROP states.
        Kind{"no fragment", Mode::Sysmem, false, false, 3}, Kind{"gmem no fragment", Mode::Gmem, false, false, 3},
    };
    struct Engine : StateBlockFixture {
        explicit Engine(std::span<const uint8_t> library) : StateBlockFixture(library)
        {
            auto descriptor = solid();
            programs[0] = engine.create_render_pipeline(descriptor);
            descriptor.layouts[0].step = vfd::StepFunction::PerInstance;
            programs[2] = engine.create_render_pipeline(descriptor);
            descriptor.layouts[0].step = vfd::StepFunction::PerVertex;
            descriptor.attributes[0].format = vfd::VertexFormat::Float3;
            programs[1] = engine.create_render_pipeline(descriptor);
            descriptor.fragment = {};
            programs[3] = engine.create_render_pipeline(descriptor);
        }
        RenderCommands encode(const Kind& kind)
        {
            RenderEncoder encoder(pass(kind.mode));
            encoder.set_pipeline(programs[kind.layout]);
            encoder.vertex().buffers[0] = {vertices};
            encoder.vertex().buffers[1] = {uniforms};
            encoder.fragment().buffers[4] = {uniforms};
            encoder.draw({.vertex_count = 3, .instance_count = 1}, {}, {}, kind.primitive_restart, kind.provoking_vertex_last);
            return engine.encode(encoder);
        }
        std::array<RenderPipeline, 4> programs;
    };
    const uint32_t first_fetch = REG_A6XX_VFD_FETCH_INSTR_INSTR(0);
    Engine used(library);
    for (const auto& kind : kinds)
        used.submit(used.encode(kind));
    for (const auto& kind : kinds) {
        Engine fresh(library);
        RenderCommands kept, made;
        require(blocks_built([&] { kept = used.encode(kind); }) == 0, "state blocks: every kind is kept");
        require(blocks_built([&] { made = fresh.encode(kind); }) != 0, "state blocks: a new engine has none");
        const auto &a = kept.streams().front(), &b = made.streams().front();
        require(a.binning.empty() == (kind.mode == Mode::Sysmem), "state blocks: the children");
        const auto blends = [](std::span<const uint32_t> words) {
            return registers_at_draws(words).at(0).contains(SP_BLEND_CNTL(A8XX).reg);
        };
        require(blends(a.rendering) && (a.binning.empty() || !blends(a.binning)),
                "state blocks: blending is state of the rendering stream only");
        for (const auto& [x, y] : {std::pair(&a.rendering, &b.rendering), std::pair(&a.binning, &b.binning)}) {
            const auto got = registers_at_draws(*x), want = registers_at_draws(*y);
            require(got.size() == want.size(), "state blocks: the same draws");
            for (size_t i = 0; i < got.size(); ++i) {
                require(got[i].size() == want[i].size(), std::string("state blocks: other registers, ") + kind.name);
                for (const auto& [reg, value] : want[i]) {
                    const auto high = want[i].find(reg + 1);
                    const bool fetch = reg >= first_fetch && reg < first_fetch + 2 * vfd::kFetchSlots;   // no address
                    if (!fetch && high != want[i].end() && high->second == uint32_t(render_aperture.base >> 32))
                        continue;   // the low half of an address: the two engines differ in their history
                    require(got[i].contains(reg) && got[i].at(reg) == value,
                            std::string("state blocks: another value, ") + kind.name);
                }
            }
        }
        used.submit(kept);
        fresh.submit(made);
    }
}

// More states than a pipeline keeps: each draw still has its own.
void state_blocks_over_the_limit(std::span<const uint8_t> library)
{
    constexpr unsigned states = 40, kept = 32;
    for (const auto mode : {Mode::Sysmem, Mode::Gmem}) {
        StateBlockFixture f(library);
        const auto program = f.engine.create_render_pipeline(f.solid());
        std::vector<NamedDraw> biases;
        for (unsigned i = 0; i < states; ++i)
            biases.push_back({"bias " + std::to_string(i), [&, i](RenderEncoder& encoder) {
                f.draw(encoder, program, float(i + 1));
            }});
        draws_find_their_registers(f.engine, f.pass(mode), biases);

        // One library function, so one set of programs, with as many vertex layouts.
        std::vector<NamedDraw> layouts;
        std::vector<RenderPipeline> programs;
        for (unsigned i = 0; i < states; ++i) {
            auto descriptor = f.solid();
            descriptor.attributes[0].offset = 4 * i;
            descriptor.attributes[3].offset = 4 * i + 16;
            descriptor.layouts[0].stride = 4 * states + 32;
            programs.push_back(f.engine.create_render_pipeline(descriptor));
        }
        const auto wide = f.engine.allocate(4096);
        for (unsigned i = 0; i < states; ++i)
            layouts.push_back({"layout " + std::to_string(i), [&, i](RenderEncoder& encoder) {
                encoder.set_pipeline(programs[i]);
                encoder.vertex().buffers[0] = {wide};
                encoder.vertex().buffers[1] = {f.uniforms};
                encoder.fragment().buffers[4] = {f.uniforms};
                encoder.draw({.vertex_count = 3, .instance_count = 1});
            }});
        draws_find_their_registers(f.engine, f.pass(mode), layouts);
        const auto built = blocks_built([&] {
            RenderEncoder encoder(f.pass(mode));
            for (const auto& draw : layouts)
                draw.add(encoder);
            f.submit(f.engine.encode(encoder));
        });
        require(built != 0 && built <= 2 * states, "state blocks: only the layouts over the limit are made again, " +
                std::to_string(built) + " of " + std::to_string(states) + ", kept " + std::to_string(kept));
    }
}

// A job outlives the pipeline whose blocks its stream was copied from: released between recording and
// encoding, between encoding and submitting, and between a refused submission and the next one.
void state_blocks_outlived_by_jobs(std::span<const uint8_t> library)
{
    auto io = std::make_shared<RetryTransport>();
    std::vector<uint32_t> words;
    RenderCommands commands;
    {
        DirectRenderEngine engine(io, render_aperture);
        const auto vertices = buffer(engine, quad);
        const auto uniforms = buffer(engine, std::array<float, 4>{});
        RenderPass pass{.width = 128, .height = 128, .mode = Mode::Gmem};
        pass.colors[0] = color(engine.allocate(512 * 128), 512);
        const auto encode = [&] {
            auto encoder = std::make_unique<RenderEncoder>(pass);
            auto program = std::make_unique<RenderPipeline>(engine.create_render_pipeline(
                pipeline(library, "quad_vs", "ca_solid_fs", rop::PixelFormat::BGRA8Unorm)));
            encoder->set_pipeline(*program);
            encoder->vertex().buffers[0] = {vertices};
            encoder->vertex().buffers[1] = {uniforms};
            encoder->fragment().buffers[4] = {uniforms};
            encoder->draw({.vertex_count = 3, .instance_count = 1});
            program.reset();
            return engine.encode(*encoder);
        };
        commands = encode();
        words = copied(commands.streams().front().rendering);
        io->lose_on_submit = true;
        try {
            engine.submit(commands);
            require(false, "state blocks: the lost submission fails");
        } catch (const std::system_error& error) {
            require(error.code().value() == kIOReturnNotResponding, "state blocks: refusal status");
        }
        io->revive();
        engine.resync();
        const auto submitted = io->mock.stats().submitted;
        require(engine.submit(commands) != 0 && io->mock.stats().submitted == submitted + 1,
                "state blocks: the job goes out after the recovery");
        require(std::ranges::equal(commands.streams().front().rendering, words), "state blocks: with the same words");
        const auto next = blocks_built([&] { require(engine.submit(encode()) != 0, "state blocks: the next frame"); });
        require(next == 0, "state blocks: a recovery loses none");
    }
}

// The blocks hold no address. A pipeline drawn by an engine that does not own its uploaded code has the
// code copied into each chunk: the same blocks, another place each time.
void state_blocks_with_moving_programs(std::span<const uint8_t> library)
{
    StateBlockFixture owner(library), other(library);
    const auto program = owner.engine.create_render_pipeline(owner.solid());
    const auto base = [&](StateBlockFixture& f, RenderCommands& commands) {
        RenderEncoder encoder(f.pass(Mode::Sysmem));
        f.draw(encoder, program);
        commands = f.engine.encode(encoder);
        const auto registers = registers_at_draws(commands.streams().front().rendering).at(0);
        std::array<uint64_t, 2> result;
        for (size_t i = 0; i < 2; ++i) {
            const uint32_t reg = i ? pack_A6XX_SP_PS_BASE({}).reg : REG_A6XX_SP_VS_BASE;
            result[i] = uint64_t(registers.at(reg + 1)) << 32 | registers.at(reg);
        }
        return result;
    };
    std::array<RenderCommands, 4> commands;
    const auto home = base(owner, commands[0]);
    uint64_t built = blocks_built([&] {
        const auto first = base(other, commands[1]), second = base(other, commands[2]);
        for (size_t i = 0; i < 2; ++i)
            require(first[i] && second[i] && first[i] != second[i], "state blocks: each chunk names its own copy of the code");
        require(base(owner, commands[3]) == home, "state blocks: the owner's code has not moved");
    });
    require(built == 0, "state blocks: moved code needs no new block");
    owner.submit(commands[0]);
    other.submit(commands[1]);
    other.submit(commands[2]);
    owner.submit(commands[3]);
}

// Threads that draw first with a new pipeline at the same moment: one block of each kind stays, and every
// stream is the one a single thread encodes.
void state_blocks_from_threads(std::span<const uint8_t> library)
{
    constexpr unsigned rounds = 24, lanes = 4, biases = 6;
    for (unsigned round = 0; round < rounds; ++round) {
        StateBlockFixture f(library);
        const auto program = f.engine.create_render_pipeline(f.solid());
        const auto mode = round % 2 ? Mode::Gmem : Mode::Sysmem;
        const auto encode = [&](const RenderBuffer& target) {
            RenderEncoder encoder(f.pass(mode, target));
            for (unsigned i = 0; i < biases; ++i)
                f.draw(encoder, program, float(i));
            return f.engine.encode(encoder);
        };
        std::array<RenderBuffer, lanes> targets;
        for (auto& target : targets)
            target = f.engine.allocate(uint64_t(f.pitch) * f.height);
        std::array<RenderCommands, lanes> commands;
        std::array<std::exception_ptr, lanes> errors;
        std::vector<std::thread> threads;
        std::atomic<unsigned> ready{0};
        for (unsigned lane = 0; lane < lanes; ++lane)
            threads.emplace_back([&, lane] {
                try {
                    ++ready;
                    while (ready != lanes) {}
                    commands[lane] = encode(targets[lane]);
                } catch (...) {
                    errors[lane] = std::current_exception();
                }
            });
        for (auto& thread : threads)
            thread.join();
        for (const auto& error : errors)
            if (error)
                std::rethrow_exception(error);
        RenderCommands single, repeat;
        require(blocks_built([&] { single = encode(targets[0]); repeat = encode(targets[0]); }) == 0,
                "state blocks: the threads left every block");
        const auto want = registers_at_draws(single.streams().front().rendering);
        const auto again = registers_at_draws(repeat.streams().front().rendering);
        for (const auto& lane : commands) {
            const auto got = registers_at_draws(lane.streams().front().rendering);
            require(got.size() == want.size() && want.size() == biases, "state blocks: every thread's draws");
            for (size_t i = 0; i < want.size(); ++i)
                for (const auto& [reg, value] : want[i])
                    require(again[i].at(reg) != value || got[i].at(reg) == value,
                            "state blocks: a thread's stream has other registers");
        }
        for (const auto& lane : commands)
            f.submit(lane);
        f.submit(single);
        f.submit(repeat);
    }
}

} // namespace

void state_blocks(std::span<const uint8_t> library)
{
    state_blocks_are_built_once(library);
    state_blocks_are_told_apart(library);
    state_blocks_over_the_limit(library);
    state_blocks_outlived_by_jobs(library);
    state_blocks_with_moving_programs(library);
    state_blocks_from_threads(library);
}
