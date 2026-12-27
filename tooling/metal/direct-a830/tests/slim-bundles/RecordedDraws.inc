// SPDX-License-Identifier: MIT
// Draws of an indirect command buffer that a shader of the same pass writes, included by render/DirectRenderTests.cpp.
//
// The mock runs no shaders. Each test writes the records after the pass is encoded and before it is submitted, so what
// is drawn can only come from what the command processor reads, never from what the CPU saw while it encoded.
struct Recorded {
    std::array<std::byte, record_bytes> bytes{};

    template <class T> void put(size_t at, T value) { std::memcpy(bytes.data() + at, &value, sizeof(value)); }
    RecordOperands operands() const
    {
        RecordOperands o;
        std::memcpy(&o, bytes.data() + record_operands, sizeof(o));
        return o;
    }
    Recorded& vertex(size_t slot, uint64_t address, uint32_t extent)
    {
        put(record_buffer(false, slot), address);
        put(record_extent(false, slot), extent);
        return *this;
    }
    Recorded& fragment(size_t slot, uint64_t address, uint32_t extent)
    {
        put(record_buffer(true, slot), address);
        put(record_extent(true, slot), extent);
        return *this;
    }
    Recorded& draw(pc_di_primtype type, uint32_t count, uint32_t instances, uint32_t first, uint32_t base_instance)
    {
        auto o = operands();
        o.base_vertex = first;
        o.base_instance = base_instance;
        o.plain = {uint32_t(type) - DI_PT_POINTLIST, instances, count};
        o.indexed = {};
        put(record_operands, o);
        return *this;
    }
    Recorded& indexed(pc_di_primtype type, bool wide, uint32_t count, uint32_t instances, int32_t base_vertex,
                      uint32_t base_instance, uint64_t indices, uint32_t limit)
    {
        auto o = operands();
        o.restarts = type == DI_PT_TRISTRIP || type == DI_PT_LINESTRIP;
        o.restart_index = wide ? UINT32_MAX : 0xffff;
        o.base_vertex = uint32_t(base_vertex);
        o.base_instance = base_instance;
        o.plain = {};
        o.indexed = {uint32_t(type) - DI_PT_POINTLIST + (wide ? 0x400u : 0u), instances, count};
        o.indices = indices;
        o.index_limit = limit;
        put(record_operands, o);
        return *this;
    }
};

// Whatever a record holds, only operands of the packets change: their headers and the driver's own words stay.
void recorded_packets()
{
    constexpr uint64_t to = 0x1000, from = 0x100000;
    vfd::FetchLayout layout;
    layout.buffers = 0b101;
    std::array<uint32_t, vfd::kMaxBindings> strides{};
    strides[0] = 24;
    strides[2] = 8;
    unsigned variants = 0;
    for (const bool own : {false, true})
        for (const unsigned kinds : {1u, 2u, 3u}) {
            const RecordedPackets made({.own_buffers = own, .plain = bool(kinds & 1), .indexed = bool(kinds & 2)}, layout,
                                       strides, true);
            const std::vector<uint32_t> before(made.words().begin(), made.words().end());
            piano::a830::detail::HeapWords copies;
            made.copy_operands(copies, to, from);
            require(copies.size() <= RecordedPackets::max_copy_words, "the copies keep to their bound");
            for (const uint32_t noise : {0u, UINT32_MAX, 0x70388003u}) { // The last is a packet's header.
                auto words = before;
                for (const auto& copy : packets(copies.words())) {
                    require(!copy.register_write && copy.id == CP_MEM_TO_MEM && !copy.payload[0], "only words are copied");
                    const auto at = [&](size_t i) { return uint64_t(copy.payload[i + 1]) << 32 | copy.payload[i]; };
                    require(at(3) >= from && at(3) + 4 <= from + record_bytes, "an operand comes from its own record");
                    uint32_t value = noise;
                    if (copy.payload.size() == 7) {
                        require(at(5) >= to + 4 * made.packets() && at(5) < to + 4 * words.size(),
                                "what is added is the driver's, past the packets");
                        value += words[(at(5) - to) / 4];
                    }
                    require(at(1) >= to && at(1) < to + 4 * made.packets(), "an operand goes into the packets");
                    words[(at(1) - to) / 4] = value;
                }
                const auto old = packets(std::span(before).first(made.packets()));
                const auto now = packets(std::span(words).first(made.packets()));
                require(old.size() == now.size(), "a record does not change how many packets there are");
                unsigned draws = 0;
                for (size_t i = 0; i < old.size(); ++i) {
                    require(old[i].register_write == now[i].register_write && old[i].id == now[i].id &&
                            old[i].payload.size() == now[i].payload.size(), "nor which they are");
                    draws += !now[i].register_write;
                    require(now[i].register_write || now[i].id == CP_DRAW_INDX_OFFSET, "registers and draws only");
                    if (now[i].register_write)
                        require((now[i].id >= vfd::kRegVfdVertexBuffer && now[i].id < vfd::kRegVfdVertexBuffer + 12) ||
                                now[i].id == vfd::kRegPcCntl || now[i].id == vfd::kRegVpcPcCntl ||
                                now[i].id == vfd::kRegPcRestartIndex || now[i].id == vfd::kRegVfdIndexOffset,
                                "the registers of a draw's operands only");
                    if (now[i].id == vfd::kRegVfdVertexBuffer + 3 || now[i].id == vfd::kRegVfdVertexBuffer + 11)
                        require(now[i].payload[0] == strides[(now[i].id - vfd::kRegVfdVertexBuffer) / 4],
                                "a stride is the pipeline's");
                }
                require(draws == unsigned(std::popcount(kinds)), "one draw of each kind the command buffer allows");
                ++variants;
            }
        }
    require(variants == 18, "every variant ran");
    std::puts("recorded-packets: 18 record contents, headers and driver words unchanged");
}

void recorded_draws(std::span<const uint8_t> library)
{
    for (const bool own : {true, false}) {
        Fixture f;
        RenderPass pass{.width = 64, .height = 32};
        pass.colors[0] = color(f.engine.allocate(8192), 256);
        pass.colors[1] = Attachment{.format = rop::PixelFormat::BGRA8Unorm, .load = tiler::LoadAction::Clear}; // Memoryless.
        RenderEncoder encoder(pass);
        const auto program = [&](const char* fragment) {
            auto descriptor = pipeline(library, "quad_vs", fragment, rop::PixelFormat::BGRA8Unorm);
            descriptor.formats.color_formats[1] = descriptor.formats.color_formats[0];
            return f.engine.create_render_pipeline(descriptor);
        };
        const auto writer = program("pointer_store_fs"), first = program("pointer_fs"), second = program("textured_fs");
        constexpr size_t commands = 7, record0 = 16;
        const auto records = f.engine.allocate(record0 + commands * record_bytes);
        const auto offsets = f.engine.allocate(256), colors = f.engine.allocate(4096), narrow = f.engine.allocate(64),
                   wide = f.engine.allocate(64), vertices = f.engine.allocate(4096), pointer = buffer(f.engine, colors.gpu_address());
        const auto written = buffer(f.engine, records.gpu_address());
        // What the last use of the buffer left: every operand is wrong.
        std::memset(records.contents().data(), 0x5a, records.size());

        const auto bind = [&](const RenderPipeline& pipeline, const RenderBuffer& args, const RenderBuffer& target) {
            f.bind(encoder, pipeline);
            encoder.vertex().buffers[1] = {offsets};
            encoder.fragment().buffers[4] = {args};
            auto reached = std::make_shared<IndirectResources>();
            reached->buffers.push_back({target});
            encoder.fragment().indirect = reached;
        };
        const auto image = tex::TextureLayout::create({.width = 16, .height = 4});
        encoder.set_texture(RenderStage::Fragment, 0, SampledTexture{{f.engine.allocate(image.size_bytes())}, image, {}});
        encoder.fragment().samplers[0] = tex::SamplerSpec{};
        bind(writer, written, records);
        encoder.draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
        auto reachable = std::make_shared<std::vector<BufferView>>();
        for (const auto& b : {offsets, colors, narrow, wide, vertices, pointer})
            reachable->push_back({b});
        const auto recorded = [&](size_t i) {
            encoder.draw_recorded({records, record0 + i * record_bytes, record_bytes},
                                  {.own_buffers = own, .plain = true, .indexed = true, .reachable = reachable});
        };
        bind(first, pointer, colors);
        for (size_t i = 0; i < 4; ++i)
            recorded(i);
        bind(second, offsets, colors);
        for (size_t i = 4; i < commands; ++i)
            recorded(i);
        encoder.draw({.vertex_count = 33, .instance_count = 1}); // The encoder's own, after them.

        f.transport->set_record_draws(true);
        const auto encoded = f.engine.encode(encoder);
        require(encoded.streams().size() == 1, "the pass that writes the commands is not split");

        // The writer runs.
        std::array<Recorded, commands> r;
        for (size_t i = 0; own && i < commands; ++i)
            r[i].vertex(0, vertices.gpu_address() + 48 * i, uint32_t(vertices.size() - 48 * i))
                .vertex(1, offsets.gpu_address() + 16 * i, uint32_t(offsets.size() - 16 * i))
                .fragment(4, pointer.gpu_address(), uint32_t(pointer.size()));
        r[0].draw(DI_PT_TRILIST, 6, 2, 3, 5);
        r[1] = {}; // Reset.
        r[2].indexed(DI_PT_TRISTRIP, false, 5, 1, -2, 7, narrow.gpu_address() + 2, 31);
        r[3].draw(DI_PT_TRILIST, 9, 0, 0, 0); // No instances.
        r[4].indexed(DI_PT_TRILIST, true, 12, 3, 1, 0, wide.gpu_address() + 8, 14);
        r[5].draw(DI_PT_POINTLIST, 1, 1, 0, 0);
        r[6].draw(DI_PT_LINESTRIP, 21, 1, 0, 0);
        for (size_t i = 0; i < commands; ++i)
            std::memcpy(records.contents().data() + record0 + i * record_bytes, r[i].bytes.data(), record_bytes);
        const auto before = f.transport->stats();
        f.submit(encoded);
        const auto after = f.transport->stats();
        require(after.passes - before.passes == 1 && after.submitted - before.submitted == 1, "one pass, submitted once");

        const auto draws = f.transport->take_draw_records();
        std::vector<uint32_t> counts;
        for (const auto& draw : draws)
            counts.push_back(draw.vertices);
        require(counts == std::vector<uint32_t>{4, 6, 5, 12, 1, 21, 33}, "the written commands draw, in order, and no others");
        const auto type = [](const test::RenderDrawRecord& draw) { return draw.initiator & 63; };
        const auto& a = draws[1];
        require(type(a) == DI_PT_TRILIST && a.instances == 2 && a.base_vertex == 3 && a.base_instance == 5 && !a.restarts,
                "a draw of primitives");
        const auto& b = draws[2];
        require(type(b) == DI_PT_TRISTRIP && b.instances == 1 && int32_t(b.base_vertex) == -2 && b.base_instance == 7 &&
                b.restarts && b.restart_index == 0xffff && b.indices == narrow.gpu_address() + 2 && b.index_limit == 31 &&
                ((b.initiator >> 10) & 3) == INDEX4_SIZE_16_BIT, "an indexed strip of 16-bit indices");
        const auto& c = draws[3];
        require(type(c) == DI_PT_TRILIST && c.instances == 3 && c.base_vertex == 1 && !c.restarts &&
                c.indices == wide.gpu_address() + 8 && c.index_limit == 14 &&
                ((c.initiator >> 10) & 3) == INDEX4_SIZE_32_BIT, "an indexed list of 32-bit indices");
        require(type(draws[4]) == DI_PT_POINTLIST && type(draws[5]) == DI_PT_LINESTRIP, "points and lines");
        const size_t commands_drawn[] = {0, 2, 4, 5, 6};
        for (size_t i = 0; i < std::size(commands_drawn); ++i) {
            const auto& vb = draws[1 + i].vertex_buffers[0];
            const size_t at = own ? 48 * commands_drawn[i] : 0;
            const auto& from = own ? vertices : f.vertices;
            require(vb.address == from.gpu_address() + at && vb.bytes == from.size() - at && vb.stride == sizeof(Vertex),
                    own ? "a command's own vertex buffer" : "the encoder's vertex buffer");
        }
        const auto& last = draws[6];
        require(last.vertex_buffers[0].address == f.vertices.gpu_address() && last.base_vertex == 0 &&
                last.base_instance == 0 && last.instances == 1, "the encoder's state is back for its own draw");
        require(draws[1].fragment_program == draws[2].fragment_program && draws[1].fragment_program != draws[4].fragment_program,
                "each command draws with its own pipeline");

        // The stream: what the writer stores is visible before the command processor reads it, its copies before it
        // fetches the packets they go into, and each run of commands copies once.
        const auto stream = packets(encoded.streams().front().rendering);
        size_t writer_at = SIZE_MAX, call = SIZE_MAX, calls = 0;
        for (size_t i = 0; i < stream.size(); ++i) {
            if (stream[i].register_write)
                continue;
            if (stream[i].id == CP_DRAW_INDX_OFFSET && writer_at == SIZE_MAX)
                writer_at = i;
            if (stream[i].id == CP_INDIRECT_BUFFER) {
                ++calls;
                if (call == SIZE_MAX)
                    call = i;
            }
        }
        require(writer_at < call && call != SIZE_MAX && calls == 1 + commands, "one buffer of copies, then one of packets each");
        const auto opcode = [&](size_t i) { return stream[i].register_write ? 0u : stream[i].id; };
        require(opcode(call - 1) == CP_WAIT_FOR_ME && opcode(call + 1) == CP_WAIT_MEM_WRITES &&
                opcode(call + 2) == CP_EVENT_WRITE7 && (stream[call + 2].payload[0] & 0xff) == CACHE_INVALIDATE7 &&
                opcode(call + 3) == CP_WAIT_FOR_IDLE && opcode(call + 4) == CP_WAIT_FOR_ME, "the copies are seen");
        bool cleaned = false, idle = false;
        for (size_t i = writer_at + 1; i < call; ++i) {
            cleaned |= opcode(i) == CP_EVENT_WRITE7 && (stream[i].payload[0] & 0xff) == CACHE_CLEAN;
            idle |= cleaned && opcode(i) == CP_WAIT_FOR_IDLE;
        }
        require(cleaned && idle, "the writer's stores are cleaned out of the cache and waited for");

        // Every word the shaders and the draws read from a record is in its place.
        const auto words = [&](const auto& packet) {
            return f.transport->read_words(uint64_t(packet.payload[1]) << 32 | packet.payload[0], packet.payload[2]);
        };
        const auto copies = words(stream[call]);
        std::set<uint64_t> sources;
        for (const auto& copy : packets(copies)) {
            const auto at = [&](size_t i) { return uint64_t(copy.payload[i + 1]) << 32 | copy.payload[i]; };
            uint32_t want = f.transport->read_words(at(3), 1).at(0);
            if (copy.payload.size() == 7)
                want += f.transport->read_words(at(5), 1).at(0);
            require(f.transport->read_words(at(1), 1).at(0) == want, "an operand is in its place");
            sources.insert(at(3) - records.gpu_address() - record0);
        }
        const auto reads = [&](size_t i, size_t at) { return sources.contains(i * record_bytes + at); };
        for (size_t i = 0; i < commands; ++i)
            require(reads(i, record_buffer(false, 1)) == own && reads(i, record_extent(false, 1)) == own &&
                    reads(i, record_buffer(true, 4)) == own && reads(i, record_buffer(false, 0)) == own,
                    "a command's own buffers reach its shaders, and only then");
        size_t limit = 0;
        for (const uint64_t at : sources)
            limit = std::max<size_t>(limit, at);
        require(limit < commands * record_bytes, "no command reads past the last");
        std::printf("recorded-draws: %s buffers, 1 pass, %zu draws, %zu words copied\n", own ? "own" : "inherited",
                    draws.size(), packets(copies).size());
    }
}

// The image of indirect-commands.draws-from-the-pass (tooling/conformance/direct-metal/cases/IndirectCommands.mm): 64
// tiles, each a command whose draw the pass's vertex function writes, with two pipelines, 16- and 32-bit indices, a base
// vertex and every fifth command reset. The native draws, run by the shaders' own arithmetic, give the pixels that program
// expects of a GPU.
void recorded_tiles(std::span<const uint8_t> library)
{
    Fixture f;
    RenderPass pass{.width = 64, .height = 64};
    pass.colors[0] = color(f.engine.allocate(64 * 64 * 4), 256);
    RenderEncoder encoder(pass);
    const RenderPipeline programs[] = {
        f.engine.create_render_pipeline(pipeline(library, "quad_vs", "pointer_fs", rop::PixelFormat::BGRA8Unorm)),
        f.engine.create_render_pipeline(pipeline(library, "quad_vs", "textured_fs", rop::PixelFormat::BGRA8Unorm))};
    const auto writer = f.engine.create_render_pipeline(pipeline(library, "quad_vs", "pointer_store_fs", rop::PixelFormat::BGRA8Unorm));
    std::array<uint32_t, 64> tiles;
    std::array<float, 64> tile_values;
    for (uint32_t i = 0; i < 64; ++i) {
        tiles[i] = i;
        tile_values[i] = float(i * 3);
    }
    const auto numbers = buffer(f.engine, tiles), values = buffer(f.engine, tile_values);
    const auto narrow = buffer(f.engine, std::array<uint16_t, 6>{9, 9, 0, 1, 2, 3});
    const auto wide = buffer(f.engine, std::array<uint32_t, 6>{9, 9, 0, 1, 2, 3});
    const auto records = f.engine.allocate(16 + 64 * record_bytes);
    const auto image = tex::TextureLayout::create({.width = 16, .height = 4});
    encoder.set_texture(RenderStage::Fragment, 0, SampledTexture{{f.engine.allocate(image.size_bytes())}, image, {}});
    encoder.fragment().samplers[0] = tex::SamplerSpec{};
    f.bind(encoder, writer);
    encoder.vertex().buffers[1] = {numbers};
    encoder.fragment().buffers[4] = {buffer(f.engine, records.gpu_address())};
    auto reached = std::make_shared<IndirectResources>();
    reached->buffers.push_back({records});
    encoder.fragment().indirect = reached;
    encoder.draw({.primitive = vfd::PrimitiveType::Point, .vertex_count = 64, .instance_count = 1});
    const auto reachable = std::make_shared<const std::vector<BufferView>>(
        std::vector<BufferView>{{numbers}, {values}, {narrow}, {wide}});
    for (size_t i = 0; i < 64; ++i) {
        encoder.set_pipeline(programs[i / 3 % 2]);
        encoder.draw_recorded({records, 16 + i * record_bytes, record_bytes},
                              {.own_buffers = true, .plain = false, .indexed = true, .reachable = reachable});
    }
    f.transport->set_record_draws(true);
    const auto encoded = f.engine.encode(encoder);
    require(encoded.streams().size() == 1, "the pass is whole");
    for (uint32_t i = 0; i < 64; ++i) {
        Recorded r;
        if (i % 5)
            r.vertex(0, numbers.gpu_address() + 4 * i, uint32_t(numbers.size() - 4 * i))
                .vertex(1, numbers.gpu_address() + 4 * i, uint32_t(numbers.size() - 4 * i))
                .fragment(4, values.gpu_address() + 4 * i, uint32_t(values.size() - 4 * i))
                .indexed(DI_PT_TRISTRIP, i % 2 == 0, 4, 1, 4, i, i % 2 ? narrow.gpu_address() + 4 : wide.gpu_address() + 8,
                         uint32_t(i % 2 ? (narrow.size() - 4) / 2 : (wide.size() - 8) / 4));
        std::memcpy(records.contents().data() + 16 + i * record_bytes, r.bytes.data(), record_bytes);
    }
    f.submit(encoded);
    const auto draws = f.transport->take_draw_records();
    require(draws.size() == 1 + 51, "the writer's draw, and one for each command that was not reset");

    // Where the fragment stage finds its buffer: the word that the record's address went to.
    std::map<uint64_t, uint64_t> arguments;
    for (const auto& packet : packets(encoded.streams().front().rendering)) {
        if (packet.register_write || packet.id != CP_INDIRECT_BUFFER)
            continue;
        const auto called = f.transport->read_words(uint64_t(packet.payload[1]) << 32 | packet.payload[0], packet.payload[2]);
        for (const auto& copy : packets(called))
            if (!copy.register_write && copy.id == CP_MEM_TO_MEM && copy.payload.size() == 5)
                arguments.emplace(uint64_t(copy.payload[4]) << 32 | copy.payload[3], uint64_t(copy.payload[2]) << 32 | copy.payload[1]);
        break; // The copies are called first.
    }
    using Pixel = std::array<float, 4>;
    std::array<Pixel, 64 * 64> pixels;
    pixels.fill({-1, -1, -1, -1});
    for (size_t n = 1; n < draws.size(); ++n) {
        const auto& draw = draws[n];
        const uint32_t tile = f.transport->read_words(draw.vertex_buffers[0].address, 1).at(0), instance = draw.base_instance;
        require(tile < 64, "a draw's vertex buffer is a tile's");
        const auto value_at = arguments.find(records.gpu_address() + 16 + tile * record_bytes + record_buffer(true, 4));
        require(value_at != arguments.end(), "the fragment stage is given the command's buffer");
        const auto address = f.transport->read_words(value_at->second, 2);
        const float value = std::bit_cast<float>(f.transport->read_words(uint64_t(address.at(1)) << 32 | address.at(0), 1).at(0));
        const bool wide_indices = (draw.initiator >> 10 & 3) == INDEX4_SIZE_32_BIT;
        uint32_t corners[2] = {}, strips = 0;
        float opaque = 1;
        for (uint32_t v = 0; v < draw.vertices; ++v) {
            const uint64_t at = draw.indices + v * (wide_indices ? 4 : 2);
            uint32_t index = f.transport->read_words(at & ~UINT64_C(3), 1).at(0) >> (at & 2 ? 16 : 0);
            if (!wide_indices)
                index &= 0xffff;
            const uint32_t id = index + draw.base_vertex;
            opaque = std::min(opaque, float(id >= 4));
            corners[0] |= uint32_t(id == 5 || id == 7) << v;
            corners[1] |= uint32_t(id == 6 || id == 7) << v;
            ++strips;
        }
        require(strips == 4 && corners[0] == 0b1010 && corners[1] == 0b1100, "a strip over the tile's four corners");
        // The fragment functions f and g add and subtract the value.
        const float sign = draw.fragment_program == draws[1].fragment_program ? 1.f : -1.f;
        for (uint32_t y = tile / 8 * 8; y < tile / 8 * 8 + 8; ++y)
            for (uint32_t x = tile % 8 * 8; x < tile % 8 * 8 + 8; ++x)
                pixels[y * 64 + x] = {sign * value, float(instance), float(tile), opaque};
    }
    for (int y = 0; y < 64; ++y)
        for (int x = 0; x < 64; ++x) {
            const int tile = y / 8 * 8 + x / 8;
            const Pixel want = tile % 5 == 0 ? Pixel{-1, -1, -1, -1}
                                             : Pixel{float(tile / 3 % 2 ? -tile * 3 : tile * 3), float(tile), float(tile), 1};
            require(pixels[y * 64 + x] == want, "a pixel of draws-from-the-pass");
        }
    std::puts("recorded-tiles: 4096 pixels of draws-from-the-pass from the native draws");
}

// Commands an earlier pass writes are not waited for either: the pass that runs them is submitted while that one is.
void recorded_after_pass(std::span<const uint8_t> library)
{
    Fixture f;
    f.transport->set_deferred_retire(4);
    f.transport->set_record_draws(true);
    const auto records = f.engine.allocate(16 + record_bytes);
    const auto target = f.engine.allocate(8192), pointer = buffer(f.engine, records.gpu_address());
    const auto encoder = [&](const char* fragment) {
        RenderPass pass{.width = 64, .height = 32, .latency_sensitive = true};
        pass.colors[0] = color(target, 256);
        auto made = std::make_unique<RenderEncoder>(pass);
        f.bind(*made, f.engine.create_render_pipeline(pipeline(library, "quad_vs", fragment, rop::PixelFormat::BGRA8Unorm)));
        made->vertex().buffers[1] = {buffer(f.engine, std::array{0.f, 0.f, 0.f, 0.f})};
        made->fragment().buffers[4] = {pointer};
        auto reached = std::make_shared<IndirectResources>();
        reached->buffers.push_back({records});
        made->fragment().indirect = reached;
        return made;
    };
    require(!f.engine.write_pending(records), "nothing writes the commands yet");
    auto writes = encoder("pointer_store_fs");
    writes->draw({.primitive = vfd::PrimitiveType::TriangleStrip, .vertex_count = 4, .instance_count = 1});
    f.engine.submit_pipelined(f.engine.encode(*writes));
    require(f.engine.submit_queued() && f.engine.write_pending(records), "the pass that writes them is on the GPU");
    auto reads = encoder("pointer_fs");
    reads->draw_recorded({records, 16, record_bytes}, {.reachable = std::make_shared<const std::vector<BufferView>>()});
    const auto commands = f.engine.encode(*reads);
    Recorded r;
    r.draw(DI_PT_TRILIST, 15, 1, 0, 0);
    std::memcpy(records.contents().data() + 16, r.bytes.data(), record_bytes);
    f.engine.submit_pipelined(commands);
    require(f.engine.submit_queued() && f.transport->in_flight_count() == 2, "both are, and the CPU waited for neither");
    const auto draws = f.transport->take_draw_records();
    require(draws.size() == 2 && draws[1].vertices == 15, "the written command draws");
    while (f.transport->in_flight_count())
        f.transport->retire_oldest();
    require(f.transport->violations().empty(), "what they used lived until they retired");
    std::puts("recorded-after-pass: two passes in flight");
}
