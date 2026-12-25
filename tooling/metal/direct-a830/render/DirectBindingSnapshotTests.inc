/* SPDX-License-Identifier: MIT */
// A render encoder's binding snapshots and pass memory (RenderEncoder, PassArena; included by
// DirectRenderTests.cpp). A draw points to immutable snapshots, a merge moves the memory they live
// in, and nothing a submission needs is left in the encoder once it is encoded. The rules are the
// mutants of binding_snapshot_mutants.py.

// Heap blocks of this thread through libmalloc's own hook: std::malloc and operator new alike. Off
// under a sanitizer, whose allocator replaces the zone.
#if defined(PIANO_RENDER_TEST_COUNT_NEW)
extern "C" void (*malloc_logger)(uint32_t type, uintptr_t zone, uintptr_t second, uintptr_t third,
                                 uintptr_t result, uint32_t skip);
#endif

namespace {

struct HeapCount {
    uint64_t blocks = 0, bytes = 0, large = 0;   // large: above 16 KiB
    uint64_t largest = 0;
};

#if defined(PIANO_RENDER_TEST_COUNT_NEW)
thread_local HeapCount* g_heap_count = nullptr;

void count_heap(uint32_t type, uintptr_t, uintptr_t second, uintptr_t third, uintptr_t, uint32_t)
{
    constexpr uint32_t allocates = 2, releases = 4;
    if (!g_heap_count || !(type & allocates))
        return;
    const uint64_t size = type & releases ? third : second;   // realloc carries the old pointer first
    ++g_heap_count->blocks;
    g_heap_count->bytes += size;
    g_heap_count->large += size > 16u << 10;
    g_heap_count->largest = std::max(g_heap_count->largest, size);
}

template<class Work>
std::optional<HeapCount> count_heap_of(Work&& work)
{
    HeapCount count;
    const auto previous = std::exchange(malloc_logger, count_heap);
    g_heap_count = &count;
    work();
    g_heap_count = nullptr;
    malloc_logger = previous;
    return count;
}
#else
template<class Work>
std::optional<HeapCount> count_heap_of(Work&& work)
{
    work();
    return std::nullopt;
}
#endif

void render_ok(int status) { require(status == PIANO_RENDER_OK, piano_render_last_error()); }

// The C API the Metal front end replays into.
struct NativeFixture {
    template<class T, void (*Destroy)(T*)>
    struct Deleter { void operator()(T* p) const { Destroy(p); } };
    using Engine = std::unique_ptr<piano_render_engine, Deleter<piano_render_engine, piano_render_engine_destroy>>;
    using Buffer = std::unique_ptr<piano_render_buffer, Deleter<piano_render_buffer, piano_render_buffer_destroy>>;
    using Pipeline = std::unique_ptr<piano_render_pipeline, Deleter<piano_render_pipeline, piano_render_pipeline_destroy>>;
    using Encoder = std::unique_ptr<piano_render_encoder, Deleter<piano_render_encoder, piano_render_encoder_destroy>>;
    using Commands = std::unique_ptr<piano_render_commands, Deleter<piano_render_commands, piano_render_commands_destroy>>;

    std::shared_ptr<test::GraphicsMock> io = std::make_shared<test::GraphicsMock>();
    SharedTransport transport = shared(io);
    Engine engine;
    Buffer target, vertices, uniform, texture;
    Pipeline program;
    static constexpr uint32_t texture_edge = 64;

    explicit NativeFixture(std::span<const uint8_t> library)
    {
        const piano_render_transport callbacks{
            .context = &transport,
            .call = [](void* ptr, uint32_t method, const void* in, size_t size, void* out, size_t* used) {
                const auto& t = *static_cast<SharedTransport*>(ptr);
                return t.call(t.context, method, in, size, out, used);
            },
            .map_cpu = [](void* ptr, uint32_t token, uint8_t coherent, uintptr_t* address, size_t* bytes) {
                const auto& t = *static_cast<SharedTransport*>(ptr);
                return t.map_cpu(t.context, token, coherent, address, bytes);
            },
            .unmap_cpu = [](void* ptr, uint32_t token, uintptr_t address) {
                const auto& t = *static_cast<SharedTransport*>(ptr);
                return t.unmap_cpu(t.context, token, address);
            },
        };
        piano_render_engine* made = nullptr;
        render_ok(piano_render_engine_create_with_transport(&callbacks, render_aperture.base, render_aperture.bytes, &made));
        engine.reset(made);
        target = allocate(8192);
        vertices = allocate(sizeof(quad));
        std::memcpy(piano_render_buffer_contents(vertices.get()), quad.data(), sizeof(quad));
        uniform = allocate(256);
        texture = allocate(texture_edge * texture_edge * 4);
        piano_render_pipeline_desc desc;
        piano_render_pipeline_defaults(&desc);
        desc.vertex = {library.data(), library.size(), "quad_vs"};
        desc.fragment = {library.data(), library.size(), "textured_fs"};
        desc.color_formats[0] = 80;
        desc.attributes[0] = {31, 0, 0};
        desc.attributes[3] = {29, 16, 0};
        desc.layouts[0].stride = sizeof(Vertex);
        piano_render_pipeline* pipeline = nullptr;
        render_ok(piano_render_pipeline_create(engine.get(), &desc, &pipeline));
        program.reset(pipeline);
    }
    Buffer allocate(uint64_t bytes)
    {
        piano_render_buffer* made = nullptr;
        render_ok(piano_render_buffer_allocate(engine.get(), bytes, &made));
        return Buffer(made);
    }
    piano_render_texture_desc described(piano_render_buffer* memory) const
    {
        return {.memory = {memory}, .format = 80, .width = texture_edge, .height = texture_edge, .levels = 1,
                .layers = 1, .samples = 1};
    }
    Encoder begin(uint32_t load = 1) const
    {
        piano_render_pass_desc pass;
        piano_render_pass_defaults(&pass);
        pass.width = 64;
        pass.height = 32;
        pass.mode = PIANO_RENDER_SYSMEM;
        pass.colors[0] = {.format = 80, .load = load, .store = 1, .backing = {{target.get()}, 0, 256}};
        piano_render_encoder* made = nullptr;
        render_ok(piano_render_begin(&pass, &made));
        return Encoder(made);
    }
    // The state calls of one canvas draw: pipeline, buffers, texture, sampler, scissor.
    void bind(piano_render_encoder* encoder, const piano_render_texture_desc& image) const
    {
        const piano_render_sampler_desc sampler{.max_anisotropy = 1, .max_lod = 16, .normalized_coordinates = 1};
        render_ok(piano_render_set_pipeline(encoder, program.get()));
        render_ok(piano_render_set_buffer(encoder, PIANO_RENDER_VERTEX, 0, {vertices.get()}));
        render_ok(piano_render_set_buffer(encoder, PIANO_RENDER_VERTEX, 1, {uniform.get()}));
        render_ok(piano_render_set_buffer(encoder, PIANO_RENDER_FRAGMENT, 4, {uniform.get()}));
        render_ok(piano_render_set_texture(encoder, PIANO_RENDER_FRAGMENT, 0, &image));
        render_ok(piano_render_set_sampler(encoder, PIANO_RENDER_FRAGMENT, 0, &sampler));
        render_ok(piano_render_set_scissor(encoder, 0, 0, 64, 32));
    }
    static void draw(piano_render_encoder* encoder)
    {
        const piano_render_draw_desc command{.primitive = 3, .count = 3, .instances = 1};
        render_ok(piano_render_draw(encoder, &command));
    }
    Commands end(const piano_render_encoder* encoder) const
    {
        piano_render_commands* made = nullptr;
        render_ok(piano_render_end(engine.get(), encoder, &made));
        return Commands(made);
    }
};

// Which snapshot each draw points to, and that a later binding changes no earlier draw.
void snapshot_semantics()
{
    Fixture f;
    const auto a = f.engine.allocate(4096), b = f.engine.allocate(4096), image = f.engine.allocate(64 * 64 * 4);
    const auto layout = tex::TextureLayout::create({.width = 64, .height = 64});
    RenderPass pass{.width = 64, .height = 32, .mode = Mode::Sysmem};
    pass.colors[0] = color(f.engine.allocate(8192), 256);
    RenderEncoder encoder(pass);
    const vfd::Draw triangle{.vertex_count = 3, .instance_count = 1};
    encoder.vertex().buffers[0] = {a};
    encoder.draw(triangle);                                                     // 0: a
    encoder.draw(triangle);                                                     // 1: nothing changed
    encoder.vertex().buffers[0] = {b};
    encoder.draw(triangle);                                                     // 2: b, the vertex stage alone
    encoder.vertex().buffers[0] = {a};
    encoder.draw(triangle);                                                     // 3: a again
    encoder.set_texture(RenderStage::Fragment, 2, SampledTexture{{image}, layout, {}});
    encoder.draw(triangle);                                                     // 4: the fragment stage alone
    encoder.clear_texture(RenderStage::Fragment, 2);
    encoder.draw(triangle);                                                     // 5: unbound
    encoder.clear_texture(RenderStage::Fragment, 2);
    encoder.state().scissor = rop::ScissorRect{1, 2, 3, 4};
    encoder.draw(triangle);                                                     // 6: unbound twice, another scissor
    const auto draws = encoder.draws();
    require(draws.size() == 7, "seven recorded draws");
    for (const auto& draw : draws)
        require(draw.vertex && draw.fragment, "a recorded draw always names both stages' snapshots");
    const auto bound = [&](size_t draw) { return draws[draw].vertex->buffers[0].buffer.gpu_address(); };
    require(bound(0) == a.gpu_address() && bound(1) == a.gpu_address() && bound(2) == b.gpu_address() &&
            bound(3) == a.gpu_address(), "a binding changed after a draw does not alter the draw");
    require(draws[0].vertex == draws[1].vertex && draws[0].fragment == draws[1].fragment,
            "two draws without a binding call share both snapshots");
    require(draws[2].vertex != draws[1].vertex && draws[2].fragment == draws[1].fragment &&
            draws[4].vertex == draws[3].vertex && draws[4].fragment != draws[3].fragment,
            "a stage changed alone leaves the other stage's snapshot shared");
    const auto* sampled = draws[4].fragment->textures[2];
    require(!draws[3].fragment->textures[2] && sampled &&
            std::get<SampledTexture>(*sampled).storage.buffer.gpu_address() == image.gpu_address() &&
            !draws[5].fragment->textures[2], "bind and unbind reach only the draws after them");
    require(draws[6].fragment == draws[5].fragment && draws[6].vertex == draws[5].vertex &&
            draws[6].state.scissor && !draws[5].state.scissor,
            "unbinding an empty slot and a dynamic state change take no snapshot");

    // Growth moves the draws, never what they point to.
    const auto* first_vertex = draws[0].vertex;
    for (unsigned i = 0; i < 200; ++i) {
        encoder.vertex().buffers[1] = {i % 2 ? a : b, i * 4};
        encoder.draw(triangle);
    }
    require(encoder.draws().size() == 207 && encoder.draws()[0].vertex == first_vertex &&
            first_vertex->buffers[0].buffer.gpu_address() == a.gpu_address(), "growth keeps the first snapshot");
    for (unsigned i = 0; i < 200; ++i)
        require(encoder.draws()[7 + i].vertex->buffers[1].offset == i * 4, "every draw keeps its own offset");

#if __has_feature(address_sanitizer)
    // A reference kept across a draw would change nothing the next draw sees; the check finds it.
    auto& kept = encoder.vertex();
    encoder.draw(triangle);
    kept.buffers[0] = {b};
    bool refused = false;
    try {
        encoder.draw(triangle);
    } catch (const std::logic_error&) {
        refused = true;
    }
    require(refused, "bindings written through a reference kept across a draw");
#endif
}

// The front end's texture calls: an equal rebind keeps the record, anything else makes a new one.
void texture_rebinding(std::span<const uint8_t> library)
{
    NativeFixture f(library);
    auto encoder = f.begin();
    const auto image = f.described(f.texture.get());
    const auto draws = [&] { return unwrap(encoder.get()).draws(); };
    const auto rebind = [&](const piano_render_texture_desc* desc) {
        render_ok(piano_render_set_texture(encoder.get(), PIANO_RENDER_FRAGMENT, 0, desc));
        f.draw(encoder.get());
        const auto all = draws();
        return all[all.size() - 1].fragment == all[all.size() - 2].fragment;
    };
    f.bind(encoder.get(), image);
    f.draw(encoder.get());
    require(rebind(&image), "the same descriptor bound again keeps the snapshot");
    // Another handle of the same memory is the same binding.
    NativeFixture::Buffer second(wrap(unwrap(f.texture.get())));
    require(rebind(std::array{f.described(second.get())}.data()), "a second handle of the same memory");
    auto changed = image;
    changed.swizzle[0] = changed.swizzle[1] = changed.swizzle[2] = changed.swizzle[3] = 1;
    require(!rebind(&changed), "another view of the same memory is another texture");
    auto writable = changed;
    writable.writable = 1;
    require(!rebind(&writable), "the last descriptor field counts");
    auto half = image;
    half.memory.length = uint64_t(f.texture_edge) * f.texture_edge * 4;
    require(!rebind(&image) && !rebind(&half), "another explicit length is another range");
    require(!rebind(nullptr) && !draws().back().fragment->textures[0] && rebind(nullptr), "unbind once, not twice");
    require(!rebind(&image) && draws().back().fragment->textures[0], "bound again after an unbind");

    // The same address and length under another lease: the draw must keep the new lease alive, the
    // owner of the first may let the range go.
    const auto heap = f.allocate(1 << 16);
    auto old_lease = std::make_shared<int>(0), new_lease = std::make_shared<int>(1);
    const std::weak_ptr<int> held = new_lease;
    const uint64_t bytes = uint64_t(f.texture_edge) * f.texture_edge * 4;
    NativeFixture::Buffer first(wrap(unwrap(heap.get()).suballocate(0, bytes, std::move(old_lease))));
    NativeFixture::Buffer alias(wrap(unwrap(heap.get()).suballocate(0, bytes, std::move(new_lease))));
    const auto one = f.described(first.get()), other = f.described(alias.get());
    require(!rebind(&one) && !rebind(&other), "the same address under another lease is another binding");
    alias.reset();
    require(!held.expired(), "the draw holds the lease it was recorded with");

#if !__has_feature(address_sanitizer) && !__has_feature(thread_sanitizer)
    // A handle freed and made again at the same address for other memory.
    auto handle = f.allocate(bytes);
    auto desc = f.described(handle.get());
    require(!rebind(&desc), "a new texture");
    bool recycled = false;
    for (unsigned i = 0; i < 1000 && !recycled; ++i) {
        const auto* address = handle.get();
        const auto next = unwrap(f.allocate(bytes).get());
        handle.reset();
        handle.reset(wrap(next));
        recycled = handle.get() == address;
        desc = f.described(handle.get());
        require(!rebind(&desc) &&
                std::get<SampledTexture>(*draws().back().fragment->textures[0]).storage.buffer.gpu_address() ==
                    next.gpu_address(), "a recycled handle address names its own memory");
    }
    require(recycled, "malloc returned a freed handle's address");
#endif
    // A texel buffer in the slot, then the earlier texture: no stale description.
    const piano_render_texel_buffer_desc texels{.memory = {f.uniform.get()}, .format = 80, .element_count = 16};
    require(!rebind(&image), "the first texture again");
    render_ok(piano_render_set_texel_buffer(encoder.get(), PIANO_RENDER_FRAGMENT, 0, &texels));
    f.draw(encoder.get());
    require(std::holds_alternative<SampledTexelBuffer>(*draws().back().fragment->textures[0]) && !rebind(&image) &&
            std::holds_alternative<SampledTexture>(*draws().back().fragment->textures[0]), "texture after texel buffer");
}

// What a merged encoder's draws point to outlives the encoder they were recorded in.
void merged_memory(std::span<const uint8_t> library)
{
    NativeFixture f(library);
    std::vector<NativeFixture::Buffer> images;
    for (unsigned i = 0; i < 4; ++i)
        images.push_back(f.allocate(uint64_t(f.texture_edge) * f.texture_edge * 4));
    const auto record = [&](unsigned pass) {
        auto encoder = f.begin(pass ? 1 : 2);
        f.bind(encoder.get(), f.described(images[pass % images.size()].get()));
        f.draw(encoder.get());
        return encoder;
    };
    for (const unsigned passes : {1u, 2u, 129u}) {
        auto into = record(0);
        for (unsigned p = 1; p < passes; ++p) {
            auto next = record(p);
            // Every other pass is itself a merge of two, so its memory is adopted memory too.
            if (p % 2 && p + 1 < passes) {
                auto last = record(++p);
                int merged = 0;
                render_ok(piano_render_merge(next.get(), last.get(), &merged));
                require(merged, "the inner passes merge");
            }
            int merged = 0;
            render_ok(piano_render_merge(into.get(), next.get(), &merged));
            require(merged && unwrap(next.get()).draws().empty(), "the pass merges and leaves no draw behind");
            // The later handle is still usable: no binding and no description of the memory it gave away.
            require(std::ranges::none_of(unwrap(next.get()).bindings(RenderStage::Fragment).textures,
                                         [](const auto* t) { return t != nullptr; }),
                    "a merged encoder names nothing in the memory it gave away");
            f.bind(next.get(), f.described(images[p % images.size()].get()));
            f.draw(next.get());
            require(unwrap(next.get()).draws().size() == 1, "a merged encoder records again");
        }
        f.io->set_record_draws(true);
        const auto commands = f.end(into.get());
        into.reset();
        render_ok(piano_render_submit(f.engine.get(), commands.get(), nullptr, nullptr));
        const auto drawn = f.io->take_draw_records();
        require(drawn.size() == passes, "every merged draw reaches the GPU once");
        for (unsigned p = 0; p < passes; ++p)
            require(drawn[p].sampled.size() == 1 &&
                    drawn[p].sampled[0].first == unwrap(images[p % images.size()].get()).gpu_address(),
                    "each merged draw samples its own texture");
    }
    // A refused merge moves nothing, and either encoder can go first.
    for (const bool into_first : {false, true}) {
        auto into = record(0), next = record(1);
        render_ok(piano_render_memory_barrier(next.get(), 1, 0, 0));
        auto barred = f.begin();
        f.bind(barred.get(), f.described(images[1].get()));
        render_ok(piano_render_memory_barrier(barred.get(), 1, 0, 0));
        f.draw(barred.get());
        int merged = 1;
        render_ok(piano_render_merge(into.get(), barred.get(), &merged));
        require(!merged && unwrap(into.get()).draws().size() == 1 && unwrap(barred.get()).draws().size() == 1,
                "a barrier before the later draw refuses the merge");
        (into_first ? into : barred).reset();
        const auto commands = f.end((into_first ? barred : into).get());
        render_ok(piano_render_submit(f.engine.get(), commands.get(), nullptr, nullptr));
    }
}

// A draw whose texture is replaced for the encode keeps the encoder's own record, and draws that
// share a snapshot get the replacement that belongs to them.
void staged_textures(std::span<const uint8_t> library)
{
    Fixture f;
    f.transport->set_record_draws(true);
    const auto textured = f.engine.create_render_pipeline(
        pipeline(library, "quad_vs", "textured_fs", rop::PixelFormat::BGRA8Unorm));
    const auto flat = f.engine.create_render_pipeline(
        pipeline(library, "quad_vs", "flat_fs", rop::PixelFormat::BGRA8Unorm));
    const auto zeros = buffer(f.engine, std::array<float, 4>{});
    // The last row of an exact-tail A8 import is shorter than its pitch: stage_a8 pads it.
    tex::TextureSpec a8{.format = tex::Format::a8_unorm, .width = 33, .height = 5};
    a8.linear_import = tex::LinearImport{64};
    const auto tail = tex::TextureLayout::create(a8);
    require(tail.minimum_backing_bytes() < tail.size_bytes(), "an exact-tail A8 layout");
    const auto xr = tex::TextureLayout::create({.format = tex::Format::bgr10_xr_srgb, .width = 32, .height = 32});
    for (const bool gamma : {false, true}) {
        const auto& layout = gamma ? xr : tail;
        const auto bytes = gamma ? xr.size_bytes() : tail.minimum_backing_bytes();
        const auto heap = f.engine.allocate(1 << 16);
        const auto one = heap.suballocate(0, bytes, std::make_shared<int>(0));
        const auto two = heap.suballocate(1 << 15, bytes, std::make_shared<int>(0));
        RenderPass pass{.width = 64, .height = 32, .mode = Mode::Sysmem};
        pass.colors[0] = color(f.engine.allocate(8192), 256);
        RenderEncoder encoder(pass);
        f.bind(encoder, textured);
        encoder.vertex().buffers[1] = {zeros};
        encoder.fragment().buffers[4] = {zeros};
        encoder.fragment().samplers[0] = tex::SamplerSpec{};
        const vfd::Draw triangle{.vertex_count = 3, .instance_count = 1};
        encoder.set_texture(RenderStage::Fragment, 0, SampledTexture{{one}, layout, {}});
        encoder.draw(triangle);
        encoder.draw(triangle);
        encoder.set_pipeline(flat);
        encoder.draw(triangle);
        encoder.set_pipeline(textured);
        encoder.set_texture(RenderStage::Fragment, 0, SampledTexture{{two}, layout, {}});
        encoder.draw(triangle);
        const auto draws = encoder.draws();
        const std::vector<const StageResources*> snapshots{draws[0].fragment, draws[1].fragment, draws[2].fragment,
                                                           draws[3].fragment};
        require(snapshots[0] == snapshots[1] && snapshots[1] == snapshots[2] && snapshots[2] != snapshots[3],
                "three draws share the first texture's snapshot");
        std::vector<uint64_t> previous;
        for (unsigned round = 0; round < 2; ++round) {
            const auto commands = f.engine.encode(encoder);
            for (size_t i = 0; i < draws.size(); ++i)
                require(draws[i].fragment == snapshots[i] &&
                        std::get<SampledTexture>(*draws[i].fragment->textures[0]).storage.buffer.gpu_address() ==
                            (i < 3 ? one : two).gpu_address(), "staging leaves the encoder's draws alone");
            f.submit(commands);
            const auto drawn = f.transport->take_draw_records();
            require(drawn.size() == 4, "four draws");
            std::set<uint64_t> copies;
            for (const size_t i : {0, 1, 3}) {
                require(drawn[i].sampled.size() == 1, "a textured draw samples one texture");
                const auto address = drawn[i].sampled[0].first;
                require(address && address != one.gpu_address() && address != two.gpu_address(),
                        "the draw samples a staged copy, not the application's memory");
                copies.insert(address);
            }
            require(copies.size() == 3, "each draw keeps the staged copy made for it");
        }
    }
}

// Nothing a submission needs is in the encoder: it goes right after encode, with every handle the
// application still had, while the job waits, runs, is lost to a GPU reset and runs again.
void encoder_released_after_encode(std::span<const uint8_t> library)
{
    auto io = std::make_shared<RetryTransport>(piano::a830::detail::MockOptions{.max_jobs = 4});
    io->mock.set_capture_snapshots(true);
    DirectRenderEngine engine(io, render_aperture);
    const auto desc = pipeline(library, "quad_vs", "textured_fs", rop::PixelFormat::BGRA8Unorm);
    const auto target = engine.allocate(1024 * 768 * 4);
    const auto layout = tex::TextureLayout::create({.width = 64, .height = 64});
    std::vector<std::weak_ptr<int>> leases;
    const auto owned = [&](uint64_t bytes) {
        auto lease = std::make_shared<int>(0);
        leases.push_back(lease);
        return engine.allocate(bytes).suballocate(0, bytes, std::move(lease));
    };
    const auto encode = [&](Mode mode, unsigned draws) {
        RenderPass pass{.width = 1024, .height = 768, .mode = mode};
        pass.colors[0] = color(target, 4096);
        pass.colors[0]->load = tiler::LoadAction::Load;
        RenderEncoder encoder(pass);
        encoder.set_pipeline(engine.create_render_pipeline(desc));
        encoder.fragment().samplers[0] = tex::SamplerSpec{};
        for (unsigned i = 0; i < draws; ++i) {
            const auto vertices = owned(sizeof(quad)), indices = owned(sizeof(::indices));
            std::memcpy(vertices.contents().data(), quad.data(), sizeof(quad));
            std::memcpy(indices.contents().data(), ::indices.data(), sizeof(::indices));
            encoder.vertex().buffers[0] = {vertices};
            encoder.vertex().buffers[1] = {owned(16)};
            encoder.fragment().buffers[4] = {owned(16)};
            encoder.set_texture(RenderStage::Fragment, 0, SampledTexture{{owned(layout.size_bytes())}, layout, {}});
            encoder.draw({.index_type = vfd::IndexType::UInt16, .vertex_count = 3, .instance_count = 1, .max_index = 2},
                         {indices});
        }
        return engine.encode(encoder);
    };
    const auto held = [&] { return std::ranges::none_of(leases, [](const auto& l) { return l.expired(); }); };
    const auto released = [&] { return std::ranges::all_of(leases, [](const auto& l) { return l.expired(); }); };
    for (const auto mode : {Mode::Sysmem, Mode::Gmem}) {
        leases.clear();
        {
            const auto commands = encode(mode, 5);
            require(leases.size() == 25 && held(), "the commands hold every resource a draw can reach");
            engine.submit_pipelined(commands);
        }
        require(engine.submit_queued() && held(), "the job holds them while it runs");
        engine.drain();
        require(released() && io->mock.violations().empty(), "retirement releases them, none earlier");
    }
    // A reset discards the job; the same commands then run again. Neither needs the encoder.
    {
        leases.clear();
        auto commands = encode(Mode::Gmem, 5);
        const auto drawn = io->mock.stats().draws;
        io->lose_on_wait = true;
        engine.submit_pipelined(commands);
        bool lost = false;
        try {
            engine.drain();
        } catch (const std::system_error&) {
            lost = true;
        }
        require(lost && !engine.lost() && held(), "a job lost to a reset keeps its resources");
        io->revive();
        engine.resync();
        engine.submit(commands);
        require(io->mock.stats().draws >= drawn + 5 && held(), "the same commands run again after the reset");
        commands = {};
        require(released() && io->mock.violations().empty(), "the last commands release them");
    }
    // The binned pass whose visibility stream overflows runs its tiles from the encoded IBs.
    {
        leases.clear();
        io->mock.overflow_next_binning_pass();
        engine.submit(encode(Mode::Gmem, 5));
        require(released() && io->mock.violations().empty(), "a visibility overflow needs nothing of the encoder");
    }
    // A pass that fails to encode gives everything back with its encoder.
    {
        leases.clear();
        const auto before = BumpArena::pool_bytes();
        bool refused = false;
        try {
            RenderPass pass{.width = 64, .height = 32, .mode = Mode::Sysmem};
            pass.colors[0] = color(target, 4096);
            RenderEncoder encoder(pass);
            encoder.vertex().buffers[0] = {owned(4096)};
            encoder.draw({.vertex_count = 3, .instance_count = 1});   // no pipeline
            (void)engine.encode(encoder);
        } catch (const std::invalid_argument&) {
            refused = true;
        }
        require(refused && released() && BumpArena::pool_bytes().first == before.first,
                "a failed encode releases the draw's resources and returns the pass memory");
    }
}

// An encoder without a draw takes no pass memory; one that is never encoded returns it.
void idle_encoders(std::span<const uint8_t> library)
{
    NativeFixture f(library);
    const auto image = f.described(f.texture.get());
    const auto one_pass = [&](bool encode) {
        auto encoder = f.begin();
        f.bind(encoder.get(), image);
        f.draw(encoder.get());
        if (encode)
            (void)f.end(encoder.get());
    };
    one_pass(true);
    const auto kept = BumpArena::pool_bytes();
    const auto before = PassArena::kind().totals();
    {
        auto encoder = f.begin(2);
        const auto commands = f.end(encoder.get());
        encoder.reset();
        render_ok(piano_render_submit(f.engine.get(), commands.get(), nullptr, nullptr));
    }
    require(PassArena::kind().totals().chunks == before.chunks, "a clear without draws takes no pass memory");
    one_pass(false);
    require(BumpArena::pool_bytes() == kept && PassArena::kind().totals().mallocs == before.mallocs,
            "an encoder that is dropped returns its memory");

    // The canvas page's shape: a thousand passes of one draw. The first ones size the pool.
    for (unsigned i = 0; i < 8; ++i)
        one_pass(true);
    const auto warm = PassArena::kind().totals();
    const auto heap = count_heap_of([&] {
        for (unsigned i = 0; i < 1000; ++i)
            one_pass(true);
    });
    const auto after = PassArena::kind().totals();
    require(after.arenas == warm.arenas + 1000 && after.mallocs == warm.mallocs,
            "a thousand one-draw passes take their memory from the pool");
    if (heap) {
        std::fprintf(stderr, "binding-snapshots: 1000 one-draw passes: %.1f heap blocks, %.0f bytes per pass, "
                     "%llu blocks above 16 KiB\n", heap->blocks / 1000., heap->bytes / 1000.,
                     (unsigned long long)heap->large);
        require(!heap->large, "no heap block above 16 KiB in a warm pass");
    }
    std::fprintf(stderr, "binding-snapshots: Draw=%zu StageResources=%zu SampledResource=%zu RenderEncoder=%zu "
                 "pass memory per one-draw pass=%llu bytes\n", sizeof(Draw), sizeof(StageResources),
                 sizeof(SampledResource), sizeof(RenderEncoder),
                 (unsigned long long)((after.used_bytes - warm.used_bytes) / 1000));
}

void binding_snapshots(std::span<const uint8_t> library)
{
    snapshot_semantics();
    texture_rebinding(library);
    merged_memory(library);
    staged_textures(library);
    encoder_released_after_encode(library);
    idle_encoders(library);
}

// Each command buffer is recorded on one thread and encoded on another, several at once, as an
// application's encoding threads and the queue workers do. Only the pool is shared.
void pass_memory_threads(std::span<const uint8_t> library)
{
    constexpr unsigned lanes = 4, frames = 24, passes = 16;
    std::vector<std::thread> threads;
    std::array<std::exception_ptr, lanes> errors;
    for (unsigned lane = 0; lane < lanes; ++lane)
        threads.emplace_back([&, lane] {
            try {
                NativeFixture f(library);
                const auto image = f.described(f.texture.get());
                for (unsigned frame = 0; frame < frames; ++frame) {
                    std::vector<NativeFixture::Encoder> recorded;
                    for (unsigned p = 0; p < passes; ++p) {
                        recorded.push_back(f.begin());
                        f.bind(recorded.back().get(), image);
                        for (unsigned d = 0; d <= (lane + p) % 3; ++d)
                            f.draw(recorded.back().get());
                    }
                    std::exception_ptr failed;
                    std::thread worker([&] {
                        try {
                            for (auto& encoder : recorded) {
                                const auto draws = unwrap(encoder.get()).draws().size();
                                const auto commands = f.end(encoder.get());
                                encoder.reset();
                                require(unwrap(commands.get()).draw_count() == draws, "every recorded draw is encoded");
                                render_ok(piano_render_submit(f.engine.get(), commands.get(), nullptr, nullptr));
                            }
                        } catch (...) {
                            failed = std::current_exception();
                        }
                    });
                    worker.join();
                    if (failed)
                        std::rethrow_exception(failed);
                }
            } catch (...) {
                errors[lane] = std::current_exception();
            }
        });
    for (auto& thread : threads)
        thread.join();
    for (const auto& error : errors)
        if (error)
            std::rethrow_exception(error);
    const auto [kept, peak] = BumpArena::pool_bytes();
    require(kept <= peak, "the pool keeps no more than its peak in use");
}

// Manual CPU benchmark of the front end's path through the C API: a frame's encoders begun, then each
// one replayed, encoded and released. Prints one line per shape and sample.
void binding_snapshots_measure(std::span<const uint8_t> library)
{
    NativeFixture f(library);
    std::vector<NativeFixture::Buffer> images;
    for (unsigned i = 0; i < 8; ++i)
        images.push_back(f.allocate(uint64_t(f.texture_edge) * f.texture_edge * 4));
    const auto thread_ns = [] { return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID); };
    struct Shape {
        const char* name;
        unsigned passes, draws, rebind;   // rebind: every n-th draw binds another texture, 0 never
    };
    // The analysis's frames: canvas one draw per pass; Maps and WindowServer many draws per pass.
    for (const auto shape : {Shape{"canvas", 956, 1, 1}, Shape{"maps", 4, 110, 8}, Shape{"windowserver", 24, 6, 1}}) {
        const unsigned repeats = std::max(1u, 4000u / (shape.passes * shape.draws));
        const auto frame = [&](std::array<uint64_t, 4>& ns) {
            std::vector<NativeFixture::Encoder> open;
            open.reserve(shape.passes);
            auto t = thread_ns();
            const auto lap = [&](unsigned phase) { const auto now = thread_ns(); ns[phase] += now - t; t = now; };
            for (unsigned p = 0; p < shape.passes; ++p)
                open.push_back(f.begin());
            lap(0);
            for (unsigned p = 0; p < shape.passes; ++p) {
                auto* encoder = open[p].get();
                f.bind(encoder, f.described(images[p % images.size()].get()));
                for (unsigned d = 0; d < shape.draws; ++d) {
                    render_ok(piano_render_set_buffer(encoder, PIANO_RENDER_VERTEX, 1, {f.uniform.get(), 16 * (d % 8)}));
                    if (shape.rebind && d % shape.rebind == 0) {
                        const auto image = f.described(images[(p + d) % images.size()].get());
                        render_ok(piano_render_set_texture(encoder, PIANO_RENDER_FRAGMENT, 0, &image));
                    }
                    f.draw(encoder);
                }
                lap(1);
                (void)f.end(encoder);
                lap(2);
                open[p].reset();
                lap(3);
            }
        };
        std::array<uint64_t, 4> ns{};
        frame(ns);
        for (unsigned sample = 0; sample < 9; ++sample) {
            ns = {};
            for (unsigned r = 0; r < repeats; ++r)
                frame(ns);
            const double passes = double(repeats) * shape.passes;
            std::printf("measure %s sample=%u us_per_pass begin=%.3f record=%.3f encode=%.3f release=%.3f "
                        "us_per_draw=%.3f\n", shape.name, sample, ns[0] / passes / 1e3, ns[1] / passes / 1e3,
                        ns[2] / passes / 1e3, ns[3] / passes / 1e3,
                        double(ns[0] + ns[1] + ns[2] + ns[3]) / passes / shape.draws / 1e3);
        }
        const auto all = count_heap_of([&] { frame(ns); });
        if (all)
            std::printf("measure %s heap per pass: blocks=%.2f bytes=%.0f above_16KiB=%.3f; per draw: bytes=%.0f\n",
                        shape.name, double(all->blocks) / shape.passes, double(all->bytes) / shape.passes,
                        double(all->large) / shape.passes, double(all->bytes) / shape.passes / shape.draws);
    }
}

} // namespace
