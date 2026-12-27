/* SPDX-License-Identifier: MIT */
// What the kernel's four rings rely on when the CP leaves one of Direct's buffers for another program's job.
//   stream  compute buffers as the engine submits them: they carry the mark, and hold nothing the CP does not keep.
//   fixture DirectStreams.h, the packets of a compute buffer and of a tiled pass that PianoA830's software CP runs
//           (adreno830/tests/test_preempt.cpp), is what this tree generates. --write writes it.
#include "DirectGmemTiler.hpp"
#include "../NBDirectComputeEngine.hpp"
#include "../mock.hpp"
#include "../pm4.hpp"
#include "../spirv_file.hpp"
#include "../transport.hpp"

#include "fd6_hw.h"
#include "freedreno_pm4.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>

using namespace piano::a830;
using namespace piano::a830::detail;

namespace {

void check(bool condition, std::string_view message)
{
    if (!condition)
        throw std::runtime_error(std::string(message));
}

// The kernel's end of the connection, and the memory the GPU reads.
struct Wire {
    struct Object { uint64_t iova = 0; uint32_t token = UINT32_MAX; const std::byte* cpu = nullptr; size_t bytes = 0; };
    std::shared_ptr<Transport> io = make_mock();
    std::map<uint64_t, Object> objects;
    uint32_t flag = NativeAdrenoParamsBufferLeave;  // what the kernel answers besides the mock's
    std::vector<NativeAdrenoAbiSubmitBuffer> submitted;
    std::vector<std::vector<uint32_t>> streams;     // as they were at the submission

    std::vector<uint32_t> words(uint64_t iova, uint64_t bytes) const
    {
        for (const auto& [handle, object] : objects) {
            if (!object.cpu || iova < object.iova || iova + bytes > object.iova + object.bytes)
                continue;
            std::vector<uint32_t> out(bytes / 4);
            std::memcpy(out.data(), object.cpu + (iova - object.iova), bytes);
            return out;
        }
        throw std::runtime_error("an IB outside the client's memory");
    }

    IOReturn submit(const void* in, size_t size, void* out, size_t* length)
    {
        std::vector<std::byte> record(static_cast<const std::byte*>(in), static_cast<const std::byte*>(in) + size);
        NativeAdrenoAbiSubmitJob head{};
        uint64_t pins = 0;
        check(NativeAdrenoSubmitJobLayout(record.data(), size, head, pins), "a well-formed record");
        for (uint32_t i = 0; i < head.buffer_count; ++i) {
            NativeAdrenoAbiSubmitBuffer buffer;
            auto* at = record.data() + NativeAdrenoAbiSubmitJobHeaderBytes + i * sizeof(buffer);
            std::memcpy(&buffer, at, sizeof(buffer));
            submitted.push_back(buffer);
            if (flag)
                buffer.bytes &= ~uint64_t(NativeAdrenoSubmitBufferLeave);
            std::memcpy(at, &buffer, sizeof(buffer));
            streams.push_back(words(buffer.iova, buffer.bytes));
        }
        return io->call(NativeAdrenoMethodSubmitJob, record.data(), size, out, length);
    }

    SharedTransport callbacks()
    {
        return {this,
            +[](void* context, unsigned method, const void* in, size_t size, void* out, size_t* length) {
                auto& wire = *static_cast<Wire*>(context);
                if (method == NativeAdrenoMethodSubmitJob)
                    return wire.submit(in, size, out, length);
                const auto status = wire.io->call(method, in, size, out, length);
                if (status != kIOReturnSuccess)
                    return status;
                if (method == NativeAdrenoMethodQuery) {
                    static_cast<NativeAdrenoAbiParams*>(out)->flags |= wire.flag;
                } else if (method == NativeAdrenoMethodBoMap) {
                    const auto& map = *static_cast<const NativeAdrenoAbiBoMap*>(in);
                    wire.objects[map.handle].iova = map.iova;
                } else if (method == NativeAdrenoMethodBoCpuMap) {
                    wire.objects[static_cast<const NativeAdrenoAbiBoCpuMap*>(in)->handle].token =
                        static_cast<NativeAdrenoAbiBoCpuMapReply*>(out)->token;
                } else if (method == NativeAdrenoMethodBoFree) {
                    wire.objects.erase(static_cast<const NativeAdrenoAbiBoFree*>(in)->handle);
                }
                return status;
            },
            +[](void* context, unsigned token, bool coherent, uintptr_t* address, size_t* length) {
                auto& wire = *static_cast<Wire*>(context);
                const auto status = wire.io->map_cpu(token, coherent, *address, *length);
                for (auto& [handle, object] : wire.objects)
                    if (status == kIOReturnSuccess && object.token == token) {
                        object.cpu = reinterpret_cast<const std::byte*>(*address);
                        object.bytes = *length;
                    }
                return status;
            },
            +[](void* context, unsigned token, uintptr_t address) {
                return static_cast<Wire*>(context)->io->unmap_cpu(token, address);
            }};
    }
};

// The packets the CP acts on itself, nested IBs in place where their words are at hand: opcode and the payload word that says what it does.
using Steps = std::vector<std::array<uint32_t, 2>>;
void walk(Steps& steps, std::span<const uint32_t> stream, const Wire* memory)
{
    Packet p{};
    while (!stream.empty()) {
        check(read_packet(stream, p), "a well-formed stream");
        if (p.register_write)
            continue;
        switch (p.id) {
        case CP_INDIRECT_BUFFER:
            if (memory) {
                walk(steps, memory->words(p.payload[0] | uint64_t(p.payload[1]) << 32, uint64_t(p.payload[2]) * 4), memory);
                break;
            }
            steps.push_back({p.id, 0});
            break;
        case CP_SET_AMBLE:
            steps.push_back({p.id, p.payload[2]});
            break;
        case CP_EXEC_CS: case CP_EXEC_CS_INDIRECT:
            steps.push_back({p.id, 0});
            break;
        case CP_THREAD_CONTROL: case CP_SET_MARKER: case CP_EVENT_WRITE7: case CP_BARRIER:
        case CP_WAIT_FOR_IDLE: case CP_WAIT_FOR_ME: case CP_CCHE_INVALIDATE: case CP_WAIT_MEM_WRITES:
        case CP_BLIT: case CP_RUN_OPENCL: case CP_DRAW_AUTO: case CP_DRAW_INDX_OFFSET: case CP_DRAW_INDIRECT_MULTI:
            steps.push_back({p.id, p.payload.empty() ? 0 : p.payload[0]});
            break;
        default:
            break;
        }
    }
}

Engine::Batch four(Engine& engine, std::span<const uint32_t> spirv, bool chained)
{
    Engine::Batch batch;
    const auto pipeline = engine.compile(spirv);
    std::vector<Buffer> buffers;
    for (unsigned i = 0; i < 9; ++i)
        buffers.push_back(engine.allocate(4096));
    for (unsigned i = 0; i < 4; ++i) {
        // Each reads what the one before wrote, or has buffers of its own.
        const unsigned in = chained ? i : 2 * i, out = chained ? i + 1 : 2 * i + 1;
        batch.dispatches.push_back({.pipeline = pipeline,
            .bindings = {{0, buffers[in], 0, 4096}, {1, buffers[in], 0, 4096}, {2, buffers[out], 0, 4096}},
            .groups = {1, 1, 1}, .barrier_before = chained && i});
    }
    return batch;
}

constexpr IovaWindow window{UINT64_C(0x101000000), 16 * 1024 * 1024};

void stream(std::span<const uint32_t> spirv)
{
    Wire wire;
    Engine engine(wire.callbacks(), window);
    auto chained = four(engine, spirv, true), apart = four(engine, spirv, false), copies = four(engine, spirv, true);
    copies.blits.push_back({2, copies.dispatches[1].bindings[2], copies.dispatches[3].bindings[0], 4096, 1, 4096, 4096, 0});
    // The API's own timestamps cut a submission at its logical command buffers.
    const std::array<size_t, 1> second{2};
    engine.wait(engine.submit(chained));
    engine.wait(engine.submit(apart));
    engine.wait(engine.submit(copies));
    engine.wait(engine.submit(apart.dispatches, {}, 0, second));
    check(wire.submitted.size() == 4, "one buffer for each submission");
    size_t dispatches = 0;
    for (size_t i = 0; i < wire.submitted.size(); ++i) {
        check(wire.submitted[i].bytes & NativeAdrenoSubmitBufferLeave, "a compute buffer says that the CP may leave it");
        Steps steps;
        walk(steps, wire.streams[i], &wire);
        bool waited = false;                        // the CP went past a WFI and would take what follows for started
        for (const auto& [op, word] : steps) {
            switch (op) {
            case CP_WAIT_FOR_IDLE: waited = true; break;
            case CP_WAIT_FOR_ME: waited = false; break;
            case CP_EXEC_CS: case CP_EXEC_CS_INDIRECT:
                check(!waited, "the ME waits between a WFI and the next dispatch");
                ++dispatches;
                break;
            case CP_SET_MARKER:
                check((word & 0xf) == RM6_COMPUTE, "no tile begins or ends in it");
                break;
            case CP_THREAD_CONTROL:
                check((word & 3) == CP_SET_THREAD_BR, "it never waits for BV");
                break;
            case CP_BLIT: case CP_RUN_OPENCL: case CP_DRAW_AUTO: case CP_DRAW_INDX_OFFSET: case CP_DRAW_INDIRECT_MULTI:
                check(false, "nothing is drawn in it");
                break;
            default: break;
            }
        }
    }
    check(dispatches == 16, "every dispatch was looked at");

    Wire older;
    older.flag = 0;
    Engine plain(older.callbacks(), window);
    plain.wait(plain.submit(four(plain, spirv, true)));
    check(older.submitted.size() == 1 && older.submitted[0].bytes % 4 == 0, "no mark for a kernel that refuses it");
}

Steps tiled_pass()
{
    using namespace tiler;
    constexpr uint64_t base = 0x1234000000;
    Pass pass{.width = 192, .height = 64};
    pass.binning = Binning::Enabled;
    pass.max_tile_width = 96;
    pass.max_tile_height = 64;
    pass.draw_count = 1;
    pass.colors[0] = Attachment{.format = Format::BGRA8, .load = LoadAction::Clear, .store = StoreAction::Store,
                                .backing = {{base + 0x400000, 768 * 64}, 768, 0, false}};
    HeapWords words;
    const auto built = build(pass, {.binning_ib = {base + 0x1000, 64}, .draw_ib = {base + 0x2000, 128},
        .vsc = {base + 0x10000, 0x200000}, .vsc_overflow = {base + 0x100, vsc_overflow_bytes}}, words);
    check(built.error == BuildError::None && !built.layout.use_sysmem && built.layout.tiles_x == 2, "a pass of two tiles");
    const auto taken = words.take();
    Steps steps;
    walk(steps, taken, nullptr);
    return steps;
}

std::string fixture(std::span<const uint32_t> spirv)
{
    Wire wire;
    Engine engine(wire.callbacks(), window);
    engine.wait(engine.submit(four(engine, spirv, true)));
    Steps compute;
    walk(compute, wire.streams.at(0), &wire);
    std::ostringstream out;
    out << "/* SPDX-License-Identifier: MIT */\n"
           "/* Written by DirectPreemptTests.cpp, which checks that it is up to date: the packets that matter to a CP that is to leave, as\n"
           " * Direct submits them, with the nested IBs in place. Each is the opcode and the word that says what it does (CP_SET_AMBLE: the\n"
           " * third, others: the first). */\n"
           "#ifndef DIRECT_STREAMS_H\n#define DIRECT_STREAMS_H\n#include <stdint.h>\n";
    const auto array = [&](const char* name, const char* what, const Steps& steps) {
        out << "/* " << what << " */\nstatic constexpr uint32_t " << name << "[][2]={";
        for (size_t i = 0; i < steps.size(); ++i) {
            char text[40];
            std::snprintf(text, sizeof(text), "%s{0x%02x,0x%x}", i % 8 ? "," : i ? ",\n    " : "\n    ", steps[i][0], steps[i][1]);
            out << text;
        }
        out << "\n};\n";
    };
    array("DirectComputeStream", "four dispatches, each of which reads what the one before wrote", compute);
    array("DirectTiledStream", "a render pass of two tiles with one draw", tiled_pass());
    out << "#endif\n";
    return out.str();
}

} // namespace

int main(int argc, char** argv)
try {
    check(argc == 4 || (argc == 5 && std::string_view(argv[4]) == "--write"),
          "usage: DirectPreemptTests stream|fixture vector-add.spv DirectStreams.h [--write]");
    const auto spirv = read_spirv(argv[2]);
    if (std::string_view(argv[1]) == "stream") {
        stream(spirv);
    } else {
        const auto expected = fixture(spirv);
        if (argc == 5)
            std::ofstream(argv[3], std::ios::binary) << expected;
        std::ifstream file(argv[3], std::ios::binary);
        std::ostringstream found;
        found << file.rdbuf();
        check(found.str() == expected, "DirectStreams.h is not what this tree generates: run this test with --write");
    }
    std::cout << "preempt " << argv[1] << " passed\n";
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
