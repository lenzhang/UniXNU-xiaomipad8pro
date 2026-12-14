/* SPDX-License-Identifier: MIT */
#include "PianoGpuInputs.h"
#include "gb71_fixture.hpp"
#include "pm4.hpp"
#include "spirv_file.hpp"
#include "transport.hpp"

#include "AdrenoPM4.h"
#include "adreno_pm4.xml.h"
#include "fd6_hw.h"
#include "freedreno/isa/ir3-isa.h"
#include "freedreno/fdl/freedreno_layout.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace piano::a830;
using namespace piano::a830::detail;

#define REQUIRE(test) do { if (!(test)) throw std::runtime_error(#test); } while (false)

namespace {

struct Shader {
    piano_direct_shader code{};
    ~Shader() { std::free(code.binary); }
};

struct Opcodes {
    unsigned isam = 0, ldib = 0, ldg = 0, stg = 0;
    unsigned fences = 0, barriers = 0, shared_loads = 0, shared_stores = 0, mads = 0;
    unsigned global_fences = 0, guarded_stores = 0, getone = 0;
    // Global fences between the first and the last workgroup barrier: a loop's own.
    unsigned fences_between_barriers = 0;
    unsigned shared_scalar = 0, shared_quad = 0;
    unsigned half_adds = 0, half_products = 0;
    unsigned outstanding = 0, peak_reads = 0, load_branches = 0;
    unsigned global_atom = 0, xor_reads = 0, back_edges = 0, shuffles = 0;
    unsigned rdown = 0, ballots = 0;
};

Opcodes inspect(const piano_direct_shader& shader)
{
    char* text = nullptr;
    size_t bytes = 0;
    FILE* stream = open_memstream(&text, &bytes);
    REQUIRE(stream);
    isa_decode_options options{};
    options.gpu_id = 800;
    options.show_errors = true;
    const auto code_bytes = shader.constant_data_offset ? shader.constant_data_offset : shader.binary_bytes;
    ir3_isa_disasm(shader.binary, code_bytes, stream, &options);
    REQUIRE(fclose(stream) == 0);
    std::unique_ptr<char, decltype(&std::free)> assembly(text, std::free);
    std::string_view program(text, bytes);
    Opcodes op;
    // A store between predt and prede carries the shared-memory bounds guard.
    bool predicated = false;
    unsigned lines = 0, first_barrier = 0, last_barrier = 0;
    std::vector<unsigned> global_fence_lines;
    while (!program.empty()) {
        ++lines;
        const auto newline = program.find('\n');
        const auto line = program.substr(0, newline);
        // These are Mesa's Gen8 mnemonics for OPC_ISAM, OPC_LDIB(_B),
        // OPC_LDG(_A) and OPC_STG(_A), including their encoding suffixes.
        const auto has = [&](std::string_view value) { return line.find(value) != line.npos; };
        op.isam += has("isam.v.") && has(".base1 ");
        if (has("(sy)"))
            op.outstanding = 0;
        if (has("isam.v.") || has("ldg.")) {
            ++op.outstanding;
            op.peak_reads = std::max(op.peak_reads, op.outstanding);
        }
        op.load_branches += has("brao ");
        op.fences += has("fence.");
        op.global_fences += has("fence.g.");
        if (has("fence.g."))
            global_fence_lines.push_back(lines);
        if (has("bar.g")) {
            first_barrier = first_barrier ? first_barrier : lines;
            last_barrier = lines;
        }
        op.barriers += has("bar.g");
        op.shared_loads += has("ldl.");
        op.shared_stores += has("stl.");
        op.guarded_stores += has("stl.") && predicated;
        predicated = has("predt") || (predicated && !has("prede"));
        op.getone += has("getone");
        op.shared_scalar += has("ldl.u32 ") && line.ends_with(", 1");
        op.shared_quad += has("ldl.u32 ") && line.ends_with(", 4");
        op.mads += has("mad.f32");
        // Cat2 can convert the result. Check for an actual half source.
        const auto comma = line.find(',');
        const bool half_source = comma != line.npos && line.find("hr", comma) != line.npos;
        op.half_adds += has("add.f ") && half_source;
        op.half_products += (has("mul.f ") && half_source) || has("mad.f16");
        op.ldib += has("ldib.");
        op.ldg += has("ldg.");
        op.stg += has("stg.");
        op.xor_reads += has("shfl.xor.");
        op.shuffles += has("shfl.");
        op.rdown += has("shfl.rdown");
        op.ballots += has("movmsk"); // ballot(true), the live-lane guard's source
        op.back_edges += has("jump #-");
        op.global_atom += has("atomic.g.");
        if (newline == std::string_view::npos)
            break;
        program.remove_prefix(newline + 1);
    }
    for (const unsigned at : global_fence_lines)
        op.fences_between_barriers += at > first_barrier && at < last_barrier;
    return op;
}

struct Fixture {
    const char* entry;
    Size local;
    uint32_t read_slots;
};

std::vector<uint8_t> load(const char* path)
{
    std::ifstream file(path, std::ios::binary);
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), {});
    REQUIRE(!data.empty());
    return data;
}

struct Tile {
    const char* entry;
    bool guarded;
};

// tile_product: one 8x8 product per Metal SIMD group in a block every lane
// executes. tile_product_guarded: the product sits in a branch the translator
// cannot prove whole-subgroup, so every tile shuffle carries its live-lane
// guard, bcsel(on, idx, lane). The guard must not send the shuffle into ir3's
// per-index waterfall loops (shfl.rdown and a jump back per distinct index).
void check_tile(std::span<const uint8_t> air, const Tile& tile)
{
    struct Result {
        Shader shader;
        const char* error = nullptr;
    } result;
    const auto consume = +[](void* opaque, const uint32_t* words, size_t count, const char* entry,
                             const piano_direct_air_abi* abi) {
        auto& r = *static_cast<Result*>(opaque);
        return piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry, abi,
                                               &r.shader.code, &r.error);
    };
    const Size threads{64, 1, 1};
    char error[1024]{};
    const auto caps = piano_direct_compute_capabilities(PIANO_GPU_CHIP_ID);
    if (piano_direct_translate_linked_air(air.data(), air.size(), tile.entry, threads.data(), false,
                                          nullptr, 0, nullptr, 0, caps, consume, &result, error, sizeof(error)))
        throw std::runtime_error(result.error ? result.error : error);
    const auto& shader = result.shader.code;
    REQUIRE(shader.physical_spirv && shader.uses_root_table && shader.root_dwords && !shader.argument_dwords);
    // The guarded kernel's limits buffer is a fourth read slot.
    REQUIRE(shader.isam_bindings == (tile.guarded ? 0xBu : 3u) && shader.writes == 4 && !shader.private_item_units);
    if (!std::getenv("PIANO_TEST_NO_DISASSEMBLY")) {
        const auto op = inspect(shader);
        std::cout << tile.entry << ": " << op.xor_reads << " constant XOR reads, " << op.rdown
                  << " shfl.rdown, " << op.back_edges << " back edges, " << op.ballots << " ballots, "
                  << shader.instruction_units << " units\n";
        REQUIRE(op.xor_reads && op.xor_reads <= 20 && !op.back_edges);
        // The guard (a ballot bit extract per read) is in the shader, and no
        // guarded shuffle fell into a waterfall loop.
        if (tile.guarded)
            REQUIRE(op.ballots && !op.rdown);
    }
}

// Simdgroup kernels must keep the native subgroup (32-lane clusters) on Gen8:
// the Emulated tier exchanges through threadgroup memory behind workgroup
// barriers (bar.g), which made MPS simdgroup-matrix GEMMs barrier-bound.
void check_tiers(std::span<const uint8_t> air)
{
    struct Result {
        Shader shader;
        const char* error = nullptr;
    };
    const auto consume = +[](void* opaque, const uint32_t* words, size_t count, const char* entry,
                             const piano_direct_air_abi* abi) {
        auto& r = *static_cast<Result*>(opaque);
        return piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry, abi,
                                               &r.shader.code, &r.error);
    };
    const auto caps = piano_direct_compute_capabilities(PIANO_GPU_CHIP_ID);
    REQUIRE(caps.native_subgroup_size == 64);
    const Size threads{128, 1, 1};
    std::vector<Opcodes> results;
    for (const char* entry : {"tier_accumulate", "tier_lockstep"}) {
        Result result;
        char error[1024]{};
        if (piano_direct_translate_linked_air(air.data(), air.size(), entry, threads.data(), false,
                                              nullptr, 0, nullptr, 0, caps, consume, &result, error,
                                              sizeof(error)))
            throw std::runtime_error(result.error ? result.error : error);
        const auto op = inspect(result.shader.code);
        std::cout << entry << ": " << op.barriers << " workgroup barriers, " << op.shuffles << " shuffles, "
                  << op.shared_loads << " shared loads, " << result.shader.code.instruction_units << " units\n";
        results.push_back(op);
    }
    // Emulated (before 12-14): accumulate 13 bar.g + 17 ldl and no shfl, lockstep 3 bar.g.
    // Cluster32: the exchange is shfl; the one workgroup barrier left in accumulate orders its
    // device-memory stores at a threadgroup-uniform place and is outside the K loop.
    const auto& accumulate = results[0];
    REQUIRE(accumulate.shuffles && !accumulate.shared_loads && accumulate.barriers <= 1 && accumulate.mads);
    const auto& lockstep = results[1];
    REQUIRE(lockstep.shuffles && !lockstep.barriers);

    // A tiled product whose one SIMD group copies both operand tiles into
    // threadgroup memory with an opaque rank and stride. The numbers cover
    // the whole shader: the fill is the only shared-memory writer.
    struct CoopFill {
        const char* entry;
        unsigned expected_stl, max_units, max_regs;
    };
    // One store per 128 threads' share of the A and B tiles: R / (128 / 16) each: 4, 8 and 12 stores.
    for (const auto& [entry, expected_stl, max_units, max_regs] :
         {CoopFill{"tier_coop_fill_16x16", 4, 60, 19}, CoopFill{"tier_coop_fill_32x32", 8, 240, 48},
          CoopFill{"tier_coop_fill_64x32", 12, 65, 32}}) {
        Result result;
        char error[1024]{};
        if (piano_direct_translate_linked_air(air.data(), air.size(), entry, threads.data(), false,
                                              nullptr, 0, nullptr, 0, caps, consume, &result, error,
                                              sizeof(error)))
            throw std::runtime_error(result.error ? result.error : error);
        const auto& shader = result.shader.code;
        const auto op = inspect(shader);
        std::cout << entry << ": " << shader.instruction_units << " units, " << shader.full_regs
                  << " regs, " << shader.shared_bytes << " B shared, linear "
                  << unsigned(shader.linear_dispatch) << ", getone " << op.getone << ", fence.g "
                  << op.global_fences << " of " << op.fences << " fences, bar.g " << op.barriers
                  << ", stl " << op.shared_stores << " (" << op.guarded_stores << " guarded), isam "
                  << op.isam << ", peak reads " << op.peak_reads << ", shfl " << op.shuffles
                  << ", back edges " << op.back_edges << '\n';
        // The widened fill: every thread's loads in flight before one wait,
        // the shared stores unguarded, no ballot loops, and no global fence
        // between the fill's barrier and the loop-closing one.
        REQUIRE(shader.linear_dispatch);
        REQUIRE(op.getone <= 1);
        REQUIRE(op.fences_between_barriers == 0);
        REQUIRE(op.shared_stores == expected_stl && !op.guarded_stores);
        REQUIRE(op.peak_reads >= 4);
        REQUIRE(shader.instruction_units <= max_units && shader.full_regs <= max_regs);
    }
}

void check_air(std::span<const uint8_t> air, const Fixture& fixture,
               std::span<const ThreadgroupMemory> shared = {},
               std::span<const FunctionConstant> constants = {})
{
    struct Compilation {
        Shader cached;
        Shader global;
        const char* error = nullptr;
        std::span<const ThreadgroupMemory> shared;
    } result{.shared = shared};
    const auto consume = +[](void* opaque, const uint32_t* words, size_t count, const char* entry,
                             const piano_direct_air_abi* abi) -> int {
        auto& r = *static_cast<Compilation*>(opaque);
        auto specialized = *abi;
        std::vector<piano_direct_spec> specs(abi->specs, abi->specs + abi->spec_count);
        for (auto& spec : specs) {
            if (spec.kind == PIANO_DIRECT_SPEC_THREADGROUP_LENGTH)
                for (const auto& memory : r.shared)
                    if (memory.index == spec.index)
                        spec.value = uint32_t(memory.length);
        }
        specialized.specs = specs.data();
        if (piano_direct_compile_air_spirv(PIANO_GPU_CHIP_ID, 0, words, count, entry,
                                          &specialized, &r.cached.code, &r.error))
            return -1;
        return piano_direct_compile_global_storage(PIANO_GPU_CHIP_ID, 0, words, count, entry,
                                                   &specialized, &r.global.code, &r.error);
    };
    std::vector<piano_direct_function_constant> values;
    for (const auto& constant : constants)
        values.push_back({constant.index, constant.metal_data_type,
                          reinterpret_cast<const uint8_t*>(constant.bytes.data()), constant.bytes.size(),
                          constant.name.data(), constant.name.size()});
    char error[2048]{};
    if (piano_direct_translate_air(air.data(), air.size(), fixture.entry, fixture.local.data(),
                                   false, values.data(), values.size(), consume, &result, error, sizeof(error)))
        throw std::runtime_error(result.error ? result.error : error);

    const auto& shader = result.cached.code;
    REQUIRE(shader.isam_bindings == fixture.read_slots);
    REQUIRE(shader.subgroup_size == 64);
    REQUIRE(!(shader.isam_bindings & shader.writes));
    REQUIRE(!result.global.code.isam_bindings);
    if (std::getenv("PIANO_TEST_NO_DISASSEMBLY"))
        return;
    const auto cached = inspect(shader);
    const auto global = inspect(result.global.code);
    std::cout << fixture.entry << " read_slots=0x" << std::hex << shader.isam_bindings << std::dec
              << " isam.v=" << cached.isam << " ldib=" << cached.ldib
              << " ldg=" << cached.ldg << " stg=" << cached.stg << " atomic.g=" << cached.global_atom
              << " global_variant_ldg=" << global.ldg << '\n';
    if (std::string_view(fixture.entry) == "gb_horizon_half") {
        REQUIRE(shader.merged_regs && shader.full_regs && !shader.half_regs);
        REQUIRE(cached.half_adds && cached.half_products);
        return;
    }
    REQUIRE((cached.stg || cached.global_atom) && (global.stg || global.global_atom));
    REQUIRE(!global.isam && !global.ldib);
    if (std::string_view(fixture.entry) == "matmul_tiled") {
        REQUIRE(!shader.private_item_units && !result.global.code.private_item_units);
        for (const auto& op : {cached, global}) {
            REQUIRE(op.fences == 1 && op.barriers == 1);
            REQUIRE(op.peak_reads >= 2 && !op.load_branches);
            REQUIRE(op.mads == 8);
            REQUIRE(op.shared_quad == 2);
            REQUIRE(op.shared_scalar == 8);
            REQUIRE(op.shared_loads == op.shared_scalar + op.shared_quad);
            REQUIRE(op.shared_scalar + 4 * op.shared_quad == 2 * op.mads);
        }
    }
    if (fixture.read_slots) {
        REQUIRE(cached.isam && !cached.ldib);
        REQUIRE(global.ldg > cached.ldg);
    } else {
        REQUIRE(!cached.isam && !cached.ldib && cached.ldg);
    }
    if (std::string_view(fixture.entry) == "vector_add" ||
        std::string_view(fixture.entry) == "vector_triad" ||
        std::string_view(fixture.entry) == "matmul_tiled") {
        REQUIRE(!cached.ldg);
        REQUIRE(cached.isam >= 2);
    }
}

void check_pm4(const piano_direct_shader& shader)
{
    constexpr uint64_t heap = UINT64_C(0x123456780000);
    const auto preamble = build_preamble();
    Dispatch d{
        .shader = shader,
        .groups = {1, 1, 1},
        .preamble = {heap - 0x4000, preamble.size() * 4},
        .code = {heap - 0x3000, 8192},
        .argument_table = {heap - 0x1000, sizeof(ArgumentTable)},
        .parameters = {heap - 0x800, sizeof(piano_direct_driver_params)},
        .writeback = {heap - 0x400, 4},
        .arguments = {{{heap + 0x100c, 0x20006}, {heap + 0x26010, 4099}, {heap + 0x30000, 4096}}},
        .tag = 42,
        .ibo_table = {heap, 2 * sizeof(tex::TextureDescriptor)},
    };
    const auto table = pack_ibo_table(d);
    constexpr uint8_t swiz[]{PIPE_SWIZZLE_X, PIPE_SWIZZLE_Y, PIPE_SWIZZLE_Z, PIPE_SWIZZLE_W};
    for (unsigned i = 0; i < 2; ++i) {
        tex::TextureDescriptor turnip;
        fdl6_buffer_view_init<A8XX>(turnip.data(), PIPE_FORMAT_R16_UINT, swiz,
                                   d.arguments[i].address, d.arguments[i].bytes, 1,
                                   FDL_SSBO_EMULATION_DISABLED);
        REQUIRE(table[i] == turnip);
    }
    REQUIRE(table[2] == tex::TextureDescriptor{});
    for (unsigned n : {2u, 3u, 4u, 255u}) {
        REQUIRE(!isam_range({heap, n * 4 - 1}, n));
        REQUIRE(!isam_range({heap + 2, n * 4}, n));
        REQUIRE(isam_range({heap + 4, n * 4}, n));
    }
    REQUIRE(!isam_range({heap, 3}) && isam_range({heap, 4}));
    REQUIRE(isam_range({heap, uint64_t(tex::max_typed_buffer_elements) * 2}));
    REQUIRE(!isam_range({heap, UINT64_C(1) << 30}));
    REQUIRE(!isam_range({heap, UINT64_C(1) << 32}));

    const auto words = build_dispatch(d);
    REQUIRE(validate_dispatch(words, d, pack_arguments(d)));
    std::vector<AdrenoPM4Packet> packets(words.size());
    size_t count = 0;
    REQUIRE(AdrenoPM4Plan(words.data(), words.size(), packets.data(), packets.size(), &count) ==
            AdrenoPM4Success);
    unsigned state = 0;
    for (const auto& packet : std::span(packets).first(count)) {
        const auto payload = std::span(words).subspan(packet.header_word + 1, packet.payload_words);
        if (packet.type == 4 && packet.identifier == REG_A7XX_SP_CS_BINDLESS_BASE(1)) {
            REQUIRE(state == 0 && payload.size() == 2);
            REQUIRE(payload[0] == (uint32_t(heap) | BINDLESS_DESCRIPTOR_64B) &&
                    payload[1] == uint32_t(heap >> 32));
            state = 1;
        }
        if (packet.type == 4 && packet.identifier == REG_A6XX_SP_CS_BINDLESS_INVALIDATE) {
            REQUIRE(state == 1 && payload.size() == 1 && payload[0] == 1);
            // Reproduce the old Gen8 encoding. The generated SP_UPDATE_CNTL
            // packer discards the Gen7 bindless bits, leaving a zero write.
            auto stale = words;
            REQUIRE(AdrenoPM4Type4(0xab1f, 1, &stale[packet.header_word]) == AdrenoPM4Success);
            stale[packet.header_word + 1] = 0;
            REQUIRE(!validate_dispatch(stale, d, pack_arguments(d)));
            state = 2;
        }
        if (packet.type == 7 && packet.identifier == CP_LOAD_STATE6_FRAG && payload.size() == 3) {
            REQUIRE(state == 2);
            REQUIRE(payload[0] == (CP_LOAD_STATE6_0_STATE_BLOCK(SB6_CS_SHADER) |
                                   CP_LOAD_STATE6_0_STATE_TYPE(ST6_UAV) |
                                   CP_LOAD_STATE6_0_STATE_SRC(SS6_BINDLESS) |
                                   CP_LOAD_STATE6_0_NUM_UNIT(2)));
            REQUIRE(payload[1] == (1u << 28) && payload[2] == 0);
            state = 3;
        }
    }
    REQUIRE(state == 3);

    std::vector<uint32_t> warm;
    append_dispatch(warm, d, {.first = false, .last = false});
    std::span<const uint32_t> stream(warm);
    Packet packet{};
    REQUIRE(read_packet(stream, packet) && !packet.register_write && packet.id == CP_WAIT_FOR_IDLE);
    REQUIRE(read_packet(stream, packet) && !packet.register_write && packet.id == CP_WAIT_FOR_ME);
    while (!stream.empty()) {
        REQUIRE(read_packet(stream, packet));
        REQUIRE(packet.register_write || packet.id != CP_EVENT_WRITE7);
    }
}

void check_batch(std::span<const uint32_t> spirv, std::span<const uint8_t> air)
{
    struct Launch {
        uint64_t heap;
        bool dependency;
        std::vector<std::array<uint64_t, 2>> ibos;
    };
    std::vector<Launch> trace;
    auto mock = make_mock_engine({.context = &trace, .complete = +[](void* opaque, const MockDispatch& d) {
        static_cast<std::vector<Launch>*>(opaque)->push_back({d.ibo_heap, d.dependency_barrier, d.ibos});
    }});
    const auto p = mock->compile(spirv);
    auto a = mock->allocate(4096), b = mock->allocate(4096), out = mock->allocate(4096);
    Engine::Batch batch{};
    for (unsigned i = 0; i < 8; ++i) {
        batch.dispatches.push_back({.pipeline = p,
            .bindings = {{0, a, i * 4, 256}, {1, b, i * 4, 256}, {2, out, i * 256, 256}},
            .groups = {1, 1, 1}});
    }
    REQUIRE(mock->wait(mock->submit(batch)));
    REQUIRE(trace.size() == 8 && mock->queue_stats().submitted == 1);
    std::vector<uint64_t> heaps;
    for (unsigned i = 0; i < trace.size(); ++i) {
        const auto& launch = trace[i];
        REQUIRE(!launch.dependency && launch.heap && launch.ibos.size() == 2);
        REQUIRE((launch.ibos[0] == std::array<uint64_t, 2>{a.gpu_address() + i * 4, 256}));
        REQUIRE((launch.ibos[1] == std::array<uint64_t, 2>{b.gpu_address() + i * 4, 256}));
        REQUIRE(std::ranges::find(heaps, launch.heap) == heaps.end());
        heaps.push_back(launch.heap);
    }

    // The same Metal range may be a read-only input and a writable output.
    std::array aliased{Binding{0, a, 4, 256}, Binding{1, b, 4, 256}, Binding{2, a, 0, 256}};
    REQUIRE(mock->wait(mock->dispatch(p, aliased, {1, 1, 1})));
    REQUIRE(trace.size() == 9 && trace.back().ibos.empty() && !trace.back().heap);
    const auto metal = mock->compile_air(std::as_bytes(air), "vector_add", {64, 1, 1});
    // Only slot zero overlaps the output. Check the compacted descriptor
    // index, a regional specialization, both aliases, and re-use after it.
    for (unsigned i = 0; i < 2; ++i) {
        REQUIRE(mock->wait(mock->dispatch_threads(metal, aliased, {86, 1, 1})));
        REQUIRE(trace.size() == 11 + i * 3);
        for (const auto& region : std::span(trace).last(2)) {
            REQUIRE(region.ibos.size() == 1 && region.heap);
            REQUIRE((region.ibos[0] == std::array<uint64_t, 2>{b.gpu_address() + 4, 256}));
        }
        auto both = aliased;
        both[1].buffer = a;
        REQUIRE(mock->wait(mock->dispatch(metal, both, {1, 1, 1})));
        REQUIRE(trace.back().ibos.empty() && !trace.back().heap);
    }
    for (unsigned bytes : {1u, 2u, 3u, 4u}) {
        std::array small{Binding{0, a, 0, bytes}, Binding{1, b, 0, 256}, Binding{2, out, 0, 256}};
        REQUIRE(mock->wait(mock->dispatch(metal, small, {1, 1, 1})));
        REQUIRE(trace.back().ibos.size() == (bytes < 4 ? 1 : 2));
    }
    // Metal's setBuffer(offset:) gives the entire suffix to each slot.
    // The only common data here are the two read-only views, and the
    // output suffixes whose proven first 256 bytes may or may not overlap.
    for (unsigned offset : {0u, 252u, 256u, 512u}) {
        Engine::Batch pair;
        for (unsigned start : {0u, offset})
            pair.dispatches.push_back({.pipeline = metal,
                .bindings = {{0, a, 0, 4096}, {1, b, 0, 4096}, {2, out, start, 4096 - start}},
                .groups = {1, 1, 1}});
        trace.clear();
        REQUIRE(mock->wait(mock->submit(pair)));
        REQUIRE(trace.size() == 2 && trace[1].dependency == (offset < 256));
        REQUIRE(trace[1].ibos[0][1] == 4096);
    }
    std::cout << "Mixed AIR alias and full fallback, including remainder groups, passed\n";
}

void check_large_fallback(std::span<const uint32_t> spirv)
{
    auto io = make_mock();
    const SharedTransport transport{
        io.get(),
        +[](void* opaque, unsigned selector, const void* in, size_t bytes, void* out, size_t* size) {
            return static_cast<Transport*>(opaque)->call(selector, in, bytes, out, size);
        },
        +[](void* opaque, unsigned token, bool cached, uintptr_t* address, size_t* bytes) {
            return static_cast<Transport*>(opaque)->map_cpu(token, cached, *address, *bytes);
        },
        +[](void* opaque, unsigned token, uintptr_t address) {
            return static_cast<Transport*>(opaque)->unmap_cpu(token, address);
        },
    };
    Engine engine(transport, {UINT64_C(0x1ff000000), 16u << 20});
    const size_t bytes = (1u << 30) + 4u;
    // Validate a synthetic borrowed address without allocating or submitting a large BO.
    auto large = engine.borrow_buffer(UINT64_C(0x100004000), bytes, io, true);
    engine.validate({.pipeline = engine.compile(spirv),
                     .bindings = {{0, large, 0, bytes}, {1, engine.allocate(256), 0, 256},
                                  {2, engine.allocate(256), 0, 256}},
                     .groups = {1, 1, 1}});
    REQUIRE(engine.queue_stats().submitted == 0);
    std::cout << "1 GiB + 4 byte binding validated through global storage\n";
}

} // namespace

int main(int argc, char** argv)
{
    try {
        if (argc == 2) {
            check_tile(load(argv[1]), {"tile_product", false});
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "guarded") {
            check_tile(load(argv[2]), {"tile_product_guarded", true});
            return 0;
        }
        if (argc == 3 && std::string_view(argv[1]) == "tiers") {
            if (std::getenv("PIANO_TEST_NO_DISASSEMBLY"))
                return 0;
            check_tiers(load(argv[2]));
            return 0;
        }
        if (argc != 5 && argc != 6)
            return 2;
        const auto spirv = read_spirv(argv[1]);
        Shader logical;
        const char* error = nullptr;
        if (piano_direct_compile(PIANO_GPU_CHIP_ID, 0, spirv.data(), spirv.size(),
                                 "main", &logical.code, &error))
            throw std::runtime_error(error);
        REQUIRE(logical.code.isam_bindings == 3 && logical.code.writes == 4);
        const bool inspect_opcodes = !std::getenv("PIANO_TEST_NO_DISASSEMBLY");
        if (inspect_opcodes) {
            const auto op = inspect(logical.code);
            REQUIRE(op.isam == 2 && op.stg == 1 && !op.ldg && !op.ldib);
        }
        check_pm4(logical.code);
        check_batch(spirv, load(argv[2]));
        check_large_fallback(spirv);
        if (argc == 6) {
            const auto words = read_spirv(argv[5]);
            Shader dynamic;
            if (piano_direct_compile(PIANO_GPU_CHIP_ID, 0, words.data(), words.size(),
                                     "main", &dynamic.code, &error))
                throw std::runtime_error(error);
            REQUIRE(dynamic.code.bindings == 7 && dynamic.code.writes == 4 && !dynamic.code.isam_bindings);
            if (inspect_opcodes) {
                const auto ops = inspect(dynamic.code);
                REQUIRE(ops.ldg == 1 && ops.stg == 1 && !ops.isam && !ops.ldib);
                std::cout << "dynamic scalar SSBO selection uses one global load and one global store\n";
            }
        }

        const auto vector_air = load(argv[2]);
        check_air(vector_air, {"vector_add", {64, 1, 1}, 3});
        check_air(vector_air, {"vector_triad", {64, 1, 1}, 3});
        check_air(load(argv[3]), {"matmul_tiled", {8, 8, 1}, 3});
        const auto gb = load(argv[4]);
        check_air(gb, {"gb_horizon_half", {16, 2, 1}, 0});
        for (const auto& [name, mask] : std::initializer_list<std::pair<const char*, uint32_t>>{
                {"background-blur", 0x11}, {"fluid-simulation", 1}, {"photo-filter", 5},
                {"face-tracking", 0}, {"horizon-detection", 1}, {"super-resolution", 1},
                {"video-filter", 1}, {"raw", 1}, {"feature-matching", 0},
                {"particle-physics", 1}}) {
            const auto fixture = gb71::make_fixture(name);
            for (const auto& step : fixture.steps)
                if (!step.buffers.empty())
                    check_air(gb, {step.entry, step.local, mask}, step.shared, step.constants);
        }
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
    return 0;
}
