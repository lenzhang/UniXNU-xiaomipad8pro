/* SPDX-License-Identifier: MIT */
// StreamWalk.hpp: the walker accepts streams the CP finishes, names each way a stream can hang it,
// and accepts the engine's compute submission in the shape the tablet gets: the timing endpoints
// select BR in IB1, then IB1 calls the preamble.
#include "GpuTiming.hpp"
#include "StreamWalk.hpp"
#include "pm4.hpp"
#include "render/DirectStreamState.hpp"

#include <iostream>
#include <map>
#include <stdexcept>

using namespace piano::a830;
using namespace piano::a830::detail;
using Words = std::vector<uint32_t>;

#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)

namespace {

constexpr uint32_t br_only = CP_THREAD_CONTROL_0_THREAD(CP_SET_THREAD_BR) | CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE;
constexpr uint64_t first = 0x3630010000, second = 0x3630020000, nested = 0x3630000000;

Words op(uint32_t opcode, std::initializer_list<uint32_t> payload)
{
    Words words{pm4_pkt7_hdr(opcode, unsigned(payload.size()))};
    words.insert(words.end(), payload);
    return words;
}

Words join(std::initializer_list<Words> parts)
{
    Words all;
    for (const auto& part : parts)
        all.insert(all.end(), part.begin(), part.end());
    return all;
}

Words call(uint64_t iova, size_t dwords, uint32_t opcode = CP_INDIRECT_BUFFER)
{
    return op(opcode, {uint32_t(iova), uint32_t(iova >> 32), uint32_t(dwords)});
}

Words thread(uint32_t value) { return op(CP_THREAD_CONTROL, {value}); }

std::string walk(const std::map<uint64_t, Words>& memory, const std::vector<uint64_t>& primaries = {first})
{
    std::vector<streamwalk::Buffer> buffers;
    for (const auto iova : primaries)
        buffers.push_back({iova, uint32_t(memory.at(iova).size())});
    streamwalk::Walker walker([&](uint64_t iova, uint32_t dwords) -> std::span<const uint32_t> {
        const auto found = memory.find(iova);
        return found == memory.end() || dwords > found->second.size() ? std::span<const uint32_t>{}
                                                                      : std::span(found->second).first(dwords);
    });
    return walker.submission(buffers);
}

unsigned rejected;

void rejects(const char* reason, const std::map<uint64_t, Words>& memory, const std::vector<uint64_t>& primaries = {first})
{
    const auto why = walk(memory, primaries);
    if (why.find(reason) == std::string::npos)
        throw std::runtime_error(std::string("expected \"") + reason + "\", got \"" + why + "\"");
    ++rejected;
}

void accepts(const std::map<uint64_t, Words>& memory, const std::vector<uint64_t>& primaries = {first})
{
    if (const auto why = walk(memory, primaries); !why.empty())
        throw std::runtime_error("a finishable stream was rejected: " + why);
}

void rules()
{
    const Words idle = op(CP_WAIT_FOR_IDLE, {});
    const Words stream_start = join({thread(CP_SET_THREAD_BOTH), idle, thread(br_only)});

    // A thread switch in IB1 (every render pass), also after a buffer that ended with BR alone.
    accepts({{first, join({thread(br_only), stream_start})}, {second, join({thread(br_only), stream_start})}}, {first, second});
    // The selection IB1 already made, repeated in the buffer it calls (the compute preamble before W-136).
    const Words repeated = join({thread(br_only), idle});
    accepts({{first, join({thread(br_only), call(nested, repeated.size())})}, {nested, repeated}});
    // Both threads enter, and both see the synchronization.
    accepts({{first, call(nested, repeated.size())}, {nested, repeated}});
    // The ring calls every primary on both threads, whatever the primary before it selected.
    accepts({{first, thread(br_only)}, {second, join({thread(CP_SET_THREAD_BOTH), call(nested, repeated.size())})},
             {nested, repeated}}, {first, second});

    // 5a3204123: BR alone enters the preamble, which then synchronizes with BV.
    const Words block = join({thread(br_only), stream_start});
    rejects("only one of them entered", {{first, join({thread(br_only), call(nested, block.size())})}, {nested, block}});
    // The same preamble entered by both threads: BV is selected again in IB2.
    rejects("selects BV in a nested buffer", {{first, call(nested, block.size())}, {nested, block}});
    const Words sync = thread(br_only | CP_THREAD_CONTROL_0_SYNC_THREADS);
    rejects("only one of them entered", {{first, join({thread(br_only), call(nested, sync.size())})}, {nested, sync}});
    const Words enabled = thread(CP_SET_THREAD_BR);
    rejects("only one of them entered", {{first, join({thread(br_only), call(nested, enabled.size())})}, {nested, enabled}});
    rejects("selects no thread", {{first, thread(0)}});

    // Buffers.
    rejects("a cycle", {{first, join({idle, call(first, 5)})}});
    rejects("a cycle", {{first, call(nested, 4, CP_INDIRECT_BUFFER_CHAIN)}, {nested, call(first, 4, CP_INDIRECT_BUFFER_CHAIN)}});
    accepts({{first, join({call(nested, 1), call(nested, 1)})}, {nested, idle}}); // twice, but not from itself
    accepts({{first, call(nested, 1, CP_INDIRECT_BUFFER_CHAIN)}, {nested, idle}});
    rejects("never read", {{first, join({call(nested, 1, CP_INDIRECT_BUFFER_CHAIN), idle})}, {nested, idle}});
    rejects("not mapped memory", {{first, call(nested, 8)}});
    rejects("not mapped memory", {{first, call(nested, 8)}, {nested, idle}});
    rejects("an empty buffer", {{first, call(nested, 0)}, {nested, idle}});
    rejects("deeper than IB2", {{first, call(nested, 4)}, {nested, call(second, 1)}, {second, idle}});
    rejects("not a whole packet", {{first, call(nested, 8)}, {nested, Words(8, 0)}});
    rejects("not a whole packet", {{first, Words{pm4_pkt7_hdr(CP_MEM_WRITE, 3), 0}}});
    rejects("not mapped memory", {{first, op(CP_SET_DRAW_STATE, {4, uint32_t(nested), uint32_t(nested >> 32)})}});
    accepts({{first, op(CP_SET_DRAW_STATE, {CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS, 0, 0})}});
    rejects("not mapped memory", {{first, op(CP_SET_AMBLE, {uint32_t(nested), uint32_t(nested >> 32), 4})}});

    // Conditional blocks.
    accepts({{first, join({op(CP_COND_REG_EXEC, {0, 1}), idle, idle})}});
    accepts({{first, join({op(CP_COND_REG_EXEC, {0, 1}), idle})}});
    rejects("past the end", {{first, join({op(CP_COND_REG_EXEC, {0, 2}), idle})}});
    rejects("+5 of 6: a conditional block ends inside a packet", {{first, join({op(CP_COND_REG_EXEC, {0, 1}), thread(CP_SET_THREAD_BR), idle})}});
    rejects("inside a packet", {{first, join({op(CP_COND_REG_EXEC, {0, 1}), thread(CP_SET_THREAD_BR)})}});

    // Waits between the threads, and on memory.
    const Words signal = op(CP_EVENT_WRITE7, {CP_EVENT_WRITE7_0_EVENT(DUMMY_EVENT) | CP_EVENT_WRITE7_0_INC_BV_COUNT});
    const Words wait = op(CP_BV_BR_COUNT_OPS, {CP_BV_BR_COUNT_OPS_0_OP(PIPE_BR_WAIT_FOR_BV)});
    accepts({{first, join({signal, wait, signal, wait})}});
    rejects("never sends", {{first, wait}});
    rejects("never sends", {{first, join({signal, wait, wait})}});
    rejects("known to satisfy", {{first, op(CP_WAIT_REG_MEM, {0, 0, 0, 1, 1, 0})}});
    rejects("has no rule", {{first, op(CP_RESET_CONTEXT_STATE, {0})}});
}

void compute_submission()
{
    const auto preamble = build_preamble();
    const GpuRange preamble_range{nested, preamble.size() * sizeof(uint32_t)};
    // The engine's primary: the preamble call, a launch, the writeback.
    const Words primary = join({call(preamble_range.address, preamble.size()), op(CP_EXEC_CS, {0, 1, 1, 1}),
        op(CP_EVENT_WRITE7, {CACHE_FLUSH7}),
        op(CP_EVENT_WRITE7, {CACHE_CLEAN | CP_EVENT_WRITE7_0_WRITE_ENABLED, 0x1000, 0, 1})});
    // What the tablet gets: engine.cpp samples the endpoints of every submission.
    Words timed;
    CHECK(timing::instrument_endpoints({second, 4096}, primary, preamble, 4096, timed));
    accepts({{first, timed}, {nested, preamble}});
    // The mock's shape, without endpoints: both threads enter the preamble.
    accepts({{first, primary}, {nested, preamble}});
    // The profiler's: the preamble inlined into IB1.
    timing::Batch batch;
    batch.shaders.resize(1);
    Words profiled;
    CHECK(timing::instrument(1, {second, 4096}, primary, preamble, 4096, profiled, batch));
    accepts({{first, profiled}});

    // The nested preamble still writes the whole stream-start block (W-136 B), once.
    std::map<uint32_t, unsigned> written;
    std::span<const uint32_t> rest(preamble);
    while (!rest.empty()) {
        Packet packet{};
        CHECK(read_packet(rest, packet));
        if (packet.register_write)
            for (size_t i = 0; i < packet.payload.size(); ++i)
                for (const auto& want : render::stream_state())
                    if (want.reg == packet.id + i) {
                        CHECK(want.value == packet.payload[i]);
                        ++written[want.reg];
                    }
    }
    CHECK(written.size() == render::stream_state().size());
    CHECK(std::ranges::all_of(written, [](const auto& entry) { return entry.second == 1; }));
}

} // namespace

int main()
{
    try {
        rules();
        compute_submission();
        std::cout << "stream-walk: " << rejected << " unfinishable streams rejected; the compute submission finishes\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "stream-walk: " << error.what() << "\n";
        return 1;
    }
}
