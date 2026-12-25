/* SPDX-License-Identifier: MIT */
#pragma once

// Could the command processor finish this submission? The host's fake kernels (mock.cpp,
// render/DirectRenderMock.cpp) walk every submission they accept, as the CP reads it, and stop the
// process on one that could hang the ring. Test side only: no device path calls this.
//
// The A830 CP is two threads (BR renders, BV bins) over one ring. The kernel's prologue selects both
// (NativeAdrenoRing::emitPrologue), then the ring calls each primary buffer (IB1). Rules, from
// adreno_pm4.xml, Turnip at ede73731 and what ran on the tablet:
//
//  - The ring's own calls are followed by both threads whatever is selected: multi-buffer jobs whose
//    buffers end with BR alone, and select BV again in the next one, run.
//  - A call inside a buffer is followed only by the threads selected there.
//  - CP_THREAD_CONTROL synchronizes BR and BV when it sets SYNC_THREADS or changes
//    CONCURRENT_BIN_DISABLE (CP_SET_AMBLE, BIN_PREAMBLE_AMBLE_TYPE). Both threads must reach it. In a
//    nested buffer that BV did not enter, BR waits for ever.
//  - A nested buffer never selects BV, even if both threads entered it: "It does everything in IB1
//    because from testing the CB logic hangs in IB2" (tu7_emit_concurrent_binning_sysmem).
//  - PIPE_BR_WAIT_FOR_BV / PIPE_BV_WAIT_FOR_BR need the other thread's count event before them.
//  - A buffer ends on a packet boundary, a conditional block ends inside its buffer on a packet
//    boundary, calls nest one level, no buffer reaches itself, and the walk is bounded.
//  - Every buffer the CP fetches commands from is mapped memory of this submission holding packets.
//
// Fails closed: a packet type the walker does not know, and every wait on memory or a register (the
// engine emits none), is an error until its rule is added here.

#include "fd6_hw.h"
#include "freedreno_pm4.h"
#include "pm4.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace piano::a830::streamwalk {

// The words at [iova, iova + 4 * dwords) if the submission may read them, else an empty span.
using Resolve = std::function<std::span<const uint32_t>(uint64_t iova, uint32_t dwords)>;

struct Buffer {
    uint64_t iova;
    uint32_t dwords;
};

class Walker {
public:
    static constexpr uint64_t word_budget = uint64_t(1) << 26;
    static constexpr unsigned max_depth = 2; // IB1 and the buffers it calls

    explicit Walker(Resolve resolve) : resolve_(std::move(resolve)) {}

    // Empty when the CP finishes the submission, else why it does not.
    std::string submission(std::span<const Buffer> buffers)
    {
        error_.clear();
        active_.clear();
        selected_ = both;
        binning_disabled_ = false;
        words_ = nested_ = counts_[0] = counts_[1] = 0;
        for (const auto& buffer : buffers)
            if (!run(buffer, 1, both, true))
                break;
        return error_;
    }

    uint64_t words() const { return words_; }
    uint64_t nested() const { return nested_; }

private:
    static constexpr uint32_t br = CP_SET_THREAD_BR, bv = CP_SET_THREAD_BV, both = CP_SET_THREAD_BOTH;

    bool fail(const Buffer& at, unsigned depth, size_t dword, const std::string& why)
    {
        char place[96];
        std::snprintf(place, sizeof(place), "IB%u 0x%llx+%zu of %u: ", depth,
                      static_cast<unsigned long long>(at.iova), dword, at.dwords);
        error_ = place + why;
        return false;
    }

    // `present`: the threads that read this buffer. `call`: entered by a call, not a draw state or amble.
    bool run(Buffer buffer, unsigned depth, uint32_t present, bool call)
    {
        const size_t entered = active_.size();
        for (;;) {
            Buffer next{};
            const bool ok = contents(buffer, depth, present, call, next);
            if (!ok)
                return false;
            if (!next.dwords)
                break;
            buffer = next; // a chain replaces its buffer
        }
        active_.resize(entered);
        return true;
    }

    bool contents(const Buffer& buffer, unsigned depth, uint32_t present, bool call, Buffer& chain)
    {
        if (call && depth > max_depth)
            return fail(buffer, depth, 0, "calls nest deeper than IB2");
        if (!buffer.dwords)
            return fail(buffer, depth, 0, "an empty buffer");
        const auto overlaps = [&](const Buffer& other) {
            return buffer.iova < other.iova + 4ull * other.dwords && other.iova < buffer.iova + 4ull * buffer.dwords;
        };
        if (std::ranges::any_of(active_, overlaps))
            return fail(buffer, depth, 0, "a cycle: the buffer is reached from itself");
        active_.push_back(buffer);
        const auto all = resolve_(buffer.iova, buffer.dwords);
        if (all.size() != buffer.dwords)
            return fail(buffer, depth, 0, "not mapped memory of this submission");
        if ((words_ += buffer.dwords) > word_budget)
            return fail(buffer, depth, 0, "the walk is not bounded");
        nested_ += depth > 1;

        std::vector<size_t> conditional_ends;
        auto rest = all;
        while (!rest.empty()) {
            const size_t at = all.size() - rest.size();
            std::erase(conditional_ends, at);
            if (std::ranges::any_of(conditional_ends, [&](size_t end) { return end < at; }))
                return fail(buffer, depth, at, "a conditional block ends inside a packet");
            detail::Packet packet{};
            if (!detail::read_packet(rest, packet))
                return fail(buffer, depth, at, "not a whole packet (never written, or cut off)");
            if (packet.register_write)
                continue;
            const auto data = packet.payload;
            const auto nested = [&](uint64_t iova, uint32_t dwords, bool is_call) {
                return run({iova, dwords}, depth + 1, present & selected_, is_call);
            };
            switch (packet.id) {
            case CP_INDIRECT_BUFFER:
            case CP_INDIRECT_BUFFER_CHAIN: {
                if (data.size() != 3)
                    return fail(buffer, depth, at, "a call without address and size");
                const Buffer target{data[0] | uint64_t(data[1]) << 32, data[2] & 0xfffff};
                if (packet.id == CP_INDIRECT_BUFFER) {
                    if (!nested(target.iova, target.dwords, true))
                        return false;
                    break;
                }
                if (!rest.empty())
                    return fail(buffer, depth, at, "packets after a chain are never read");
                if (!target.dwords)
                    return fail(buffer, depth, at, "a chain to an empty buffer");
                chain = target;
                break;
            }
            case CP_SET_DRAW_STATE:
                if (data.size() % 3)
                    return fail(buffer, depth, at, "a cut-off draw state group");
                for (size_t i = 0; i < data.size(); i += 3) {
                    const uint32_t count = data[i] & CP_SET_DRAW_STATE__0_COUNT__MASK;
                    if (count && !(data[i] & (CP_SET_DRAW_STATE__0_DISABLE | CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS)) &&
                        !nested(data[i + 1] | uint64_t(data[i + 2]) << 32, count, false))
                        return false;
                }
                break;
            case CP_SET_AMBLE:
                if (data.size() != 3)
                    return fail(buffer, depth, at, "a cut-off amble");
                if (const uint32_t count = data[2] & 0xfffff;
                    count && !nested(data[0] | uint64_t(data[1]) << 32, count, false))
                    return false;
                break;
            case CP_COND_REG_EXEC:
            case CP_COND_EXEC: {
                if (data.size() < 2 || data.back() > rest.size())
                    return fail(buffer, depth, at, "a conditional block runs past the end of its buffer");
                conditional_ends.push_back(all.size() - rest.size() + data.back());
                break;
            }
            case CP_THREAD_CONTROL:
                if (!thread_control(buffer, depth, at, present, data))
                    return false;
                break;
            case CP_EVENT_WRITE7:
                if (data.empty())
                    return fail(buffer, depth, at, "an event without a type");
                counts_[0] += bool(data[0] & CP_EVENT_WRITE7_0_INC_BR_COUNT);
                counts_[1] += bool(data[0] & CP_EVENT_WRITE7_0_INC_BV_COUNT);
                break;
            case CP_BV_BR_COUNT_OPS: {
                const uint32_t op = data.empty() ? UINT32_MAX : data[0] & 0xf;
                if (op != PIPE_BR_WAIT_FOR_BV && op != PIPE_BV_WAIT_FOR_BR)
                    break;
                auto& signalled = counts_[op == PIPE_BR_WAIT_FOR_BV];
                if (!signalled)
                    return fail(buffer, depth, at, "one CP thread waits for a count event the other never sends");
                --signalled;
                break;
            }
            case CP_WAIT_REG_MEM:
            case CP_WAIT_REG_EQ:
            case CP_WAIT_TIMESTAMP:
            case CP_WAIT_TWO_REGS:
                return fail(buffer, depth, at, "a wait nothing in the walked stream is known to satisfy");
            // Packets that end by themselves.
            case CP_NOP:
            case CP_WAIT_FOR_IDLE:
            case CP_WAIT_FOR_ME:
            case CP_WAIT_MEM_WRITES:
            case CP_BARRIER:
            case CP_CCHE_INVALIDATE:
            case CP_LOAD_STATE6:
            case CP_LOAD_STATE6_FRAG:
            case CP_LOAD_STATE6_GEOM:
            case CP_MEM_TO_MEM:
            case CP_MEM_TO_REG:
            case CP_MEM_TO_SCRATCH_MEM:
            case CP_MEM_WRITE:
            case CP_MEMCPY:
            case CP_REG_TO_MEM:
            case CP_REG_TEST:
            case CP_COND_WRITE5:
            case CP_SET_MARKER:
            case CP_SET_MODE:
            case CP_SET_PSEUDO_REG:
            case CP_SET_VISIBILITY_OVERRIDE:
            case CP_SET_BIN_DATA5_OFFSET:
            case CP_SKIP_IB2_ENABLE_GLOBAL:
            case CP_SKIP_IB2_ENABLE_LOCAL:
            case CP_BLIT:
            case CP_EXEC_CS:
            case CP_EXEC_CS_INDIRECT:
            case CP_DRAW_INDX_OFFSET:
            case CP_DRAW_INDIRECT:
            case CP_DRAW_INDX_INDIRECT:
            case CP_DRAW_INDIRECT_MULTI:
                break;
            default:
                return fail(buffer, depth, at, "packet type " + std::to_string(packet.id) + " has no rule in StreamWalk.hpp");
            }
        }
        if (std::ranges::any_of(conditional_ends, [&](size_t end) { return end != all.size(); }))
            return fail(buffer, depth, all.size(), "a conditional block ends inside a packet");
        return true;
    }

    bool thread_control(const Buffer& buffer, unsigned depth, size_t at, uint32_t present, std::span<const uint32_t> data)
    {
        const uint32_t threads = data.size() == 1 ? data[0] & both : 0;
        if (!threads)
            return fail(buffer, depth, at, "CP_THREAD_CONTROL selects no thread");
        const bool disable = data[0] & CP_THREAD_CONTROL_0_CONCURRENT_BIN_DISABLE;
        const bool sync = disable != binning_disabled_ || (data[0] & CP_THREAD_CONTROL_0_SYNC_THREADS);
        if (depth > 1) {
            if (sync && present != both)
                return fail(buffer, depth, at, "CP_THREAD_CONTROL synchronizes BR and BV in a nested buffer that only one of them entered");
            if (threads & bv)
                return fail(buffer, depth, at, "CP_THREAD_CONTROL selects BV in a nested buffer");
        }
        binning_disabled_ = disable;
        selected_ = threads;
        return true;
    }

    Resolve resolve_;
    std::vector<Buffer> active_;
    std::string error_;
    uint32_t selected_ = both;
    bool binning_disabled_ = false;
    uint64_t words_ = 0, nested_ = 0;
    uint64_t counts_[2]{}; // unconsumed count events of BR, BV
};

// The gate: every submission a fake kernel accepts passes here. PIANO_STREAM_WALK_LOG=FILE appends one
// line per walked submission, so that a run can show the gate saw its streams.
inline void require_finishable(const char* who, std::span<const Buffer> buffers, Resolve resolve)
{
    Walker walker(std::move(resolve));
    const auto why = walker.submission(buffers);
    static const char* const path = std::getenv("PIANO_STREAM_WALK_LOG");
    if (path && *path)
        if (FILE* file = std::fopen(path, "a")) {
            std::fprintf(file, "%s buffers=%zu nested=%llu words=%llu %s\n", who, buffers.size(),
                         static_cast<unsigned long long>(walker.nested()),
                         static_cast<unsigned long long>(walker.words()), why.empty() ? "ok" : why.c_str());
            std::fclose(file);
        }
    if (why.empty())
        return;
    std::fprintf(stderr, "stream-walk: the CP would never finish this %s submission: %s\n", who, why.c_str());
    std::abort();
}

} // namespace piano::a830::streamwalk
