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
//  - Only BV advances the BV count (INC_BV_COUNT) and only BR the BR count. BR waits until BV > BR, BV
//    until BR + offset > BV (CP_EVENT_WRITE7, CP_BV_BR_COUNT_OPS). The events must be earlier in the
//    stream. The counts start equal and must end equal, because the next submission starts from them.
//  - Code that may not run where it stands sends no count event, waits for none and selects no thread:
//    a conditional block (the CP may skip it), a draw state (runs at a draw), an amble (runs at a
//    context switch), and every buffer reached from one. The rest of it is still checked.
//  - A buffer ends on a packet boundary, a conditional block ends inside its buffer on a packet
//    boundary, calls nest two levels (IB3: a draw buffer calls the packets of an indirect command, as tu_draw_memory
//    of yzddmr6/onepluspad-2pro-macos 8ba1bacd does on this GPU), no buffer reaches itself, and the walk is bounded.
//  - Every buffer the CP fetches commands from is mapped memory of this submission holding packets.
//
// Fails closed: a packet type the walker does not know, and every wait on memory or a register (the
// engine emits none), is an error until its rule is added here. So are clearing the counts, whose order
// between the threads no reference gives, and skipping of called buffers (CP_SKIP_IB2_ENABLE_*).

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
    static constexpr unsigned max_depth = 3; // IB1, the buffers it calls and those they call

    explicit Walker(Resolve resolve) : resolve_(std::move(resolve)) {}

    // Empty when the CP finishes the submission, else why it does not.
    std::string submission(std::span<const Buffer> buffers)
    {
        error_.clear();
        active_.clear();
        selected_ = both;
        binning_disabled_ = false;
        words_ = nested_ = bv_count_ = br_count_ = br_offset_ = 0;
        for (const auto& buffer : buffers)
            if (!run(buffer, 1, both, Entry::call))
                return error_;
        if (bv_count_ != br_count_)
            error_ = "the submission leaves the counts of BV and BR different (" + std::to_string(bv_count_) + ", " +
                     std::to_string(br_count_) + "): a wait of the next one may never end";
        return error_;
    }

    uint64_t words() const { return words_; }
    uint64_t nested() const { return nested_; }

private:
    // How a buffer is entered: by a call that runs, by a call that may be skipped, or for later.
    enum class Entry { call, skippable, deferred };

    static constexpr uint32_t br = CP_SET_THREAD_BR, bv = CP_SET_THREAD_BV, both = CP_SET_THREAD_BOTH;

    bool fail(const Buffer& at, unsigned depth, size_t dword, const std::string& why)
    {
        char place[96];
        std::snprintf(place, sizeof(place), "IB%u 0x%llx+%zu of %u: ", depth,
                      static_cast<unsigned long long>(at.iova), dword, at.dwords);
        error_ = place + why;
        return false;
    }

    // `present`: the threads that read this buffer.
    bool run(Buffer buffer, unsigned depth, uint32_t present, Entry entry)
    {
        const size_t entered = active_.size();
        for (;;) {
            Buffer next{};
            const bool ok = contents(buffer, depth, present, entry, next);
            if (!ok)
                return false;
            if (!next.dwords)
                break;
            buffer = next; // a chain replaces its buffer
        }
        active_.resize(entered);
        return true;
    }

    bool contents(const Buffer& buffer, unsigned depth, uint32_t present, Entry entry, Buffer& chain)
    {
        if (entry != Entry::deferred && depth > max_depth)
            return fail(buffer, depth, 0, "calls nest deeper than IB3");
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
            const uint32_t running = present & selected_; // the threads that execute this packet
            // conditional_ends holds only blocks still open here, so an end means the CP may skip this packet.
            const bool certain = entry == Entry::call && conditional_ends.empty();
            const auto may_not_run = [&](const char* what) {
                return fail(buffer, depth, at, std::string(what) +
                            " in a conditional block, draw state or amble, which may not run here");
            };
            const auto nested = [&](uint64_t iova, uint32_t dwords, Entry how) {
                return run({iova, dwords}, depth + 1, running, how);
            };
            switch (packet.id) {
            case CP_INDIRECT_BUFFER:
            case CP_INDIRECT_BUFFER_CHAIN: {
                if (data.size() != 3)
                    return fail(buffer, depth, at, "a call without address and size");
                const Buffer target{data[0] | uint64_t(data[1]) << 32, data[2] & 0xfffff};
                if (packet.id == CP_INDIRECT_BUFFER) {
                    // What a deferred buffer calls is deferred too, but its depth counts as a call's.
                    if (!nested(target.iova, target.dwords, certain ? Entry::call : Entry::skippable))
                        return false;
                    break;
                }
                if (!conditional_ends.empty())
                    return may_not_run("a chain");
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
                        !nested(data[i + 1] | uint64_t(data[i + 2]) << 32, count, Entry::deferred))
                        return false;
                }
                break;
            case CP_SET_AMBLE:
                if (data.size() != 3)
                    return fail(buffer, depth, at, "a cut-off amble");
                if (const uint32_t count = data[2] & 0xfffff;
                    count && !nested(data[0] | uint64_t(data[1]) << 32, count, Entry::deferred))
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
                if (!certain)
                    return may_not_run("CP_THREAD_CONTROL");
                if (!thread_control(buffer, depth, at, present, data))
                    return false;
                break;
            case CP_EVENT_WRITE7:
                if (data.empty())
                    return fail(buffer, depth, at, "an event without a type");
                if (const uint32_t advance = data[0] & (CP_EVENT_WRITE7_0_INC_BR_COUNT | CP_EVENT_WRITE7_0_INC_BV_COUNT)) {
                    if (!certain)
                        return may_not_run("a count event");
                    if ((advance & CP_EVENT_WRITE7_0_INC_BV_COUNT) && running != bv)
                        return fail(buffer, depth, at, "only BV advances the BV count");
                    if ((advance & CP_EVENT_WRITE7_0_INC_BR_COUNT) && running != br)
                        return fail(buffer, depth, at, "only BR advances the BR count");
                    ++(running == bv ? bv_count_ : br_count_);
                }
                break;
            case CP_BV_BR_COUNT_OPS:
                if (!certain)
                    return may_not_run("CP_BV_BR_COUNT_OPS");
                if (!count_op(buffer, depth, at, running, data))
                    return false;
                break;
            case CP_SKIP_IB2_ENABLE_GLOBAL:
            case CP_SKIP_IB2_ENABLE_LOCAL:
                if (data.size() != 1 || data[0])
                    return fail(buffer, depth, at, "skipping of called buffers has no rule in StreamWalk.hpp");
                break;
            case CP_SET_SUBDRAW_SIZE:
                // How many vertices of the next patch draws go to the tessellator at a time (tu6_draw_common).
                // It ends by itself, but a draw cut into pieces of nothing would not.
                if (data.size() != 1 || !data[0])
                    return fail(buffer, depth, at, "a subdraw size of zero has no rule in StreamWalk.hpp");
                break;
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

    bool count_op(const Buffer& buffer, unsigned depth, size_t at, uint32_t running, std::span<const uint32_t> data)
    {
        const uint32_t op = data.empty() ? 0 : data[0] & CP_BV_BR_COUNT_OPS_0_OP__MASK;
        switch (op) {
        case PIPE_SET_BR_OFFSET:
            if (data.size() != 2)
                return fail(buffer, depth, at, "the BR offset is missing");
            if (running != both)
                return fail(buffer, depth, at, "the BR offset is not set by both pipes");
            br_offset_ = data[1] & CP_BV_BR_COUNT_OPS_1_BR_OFFSET__MASK;
            return true;
        case PIPE_BR_WAIT_FOR_BV:
        case PIPE_BV_WAIT_FOR_BR: {
            // The waiting pipe's own count is exact here; the other pipe's can only be higher.
            const bool br_waits = op == PIPE_BR_WAIT_FOR_BV;
            if (running != (br_waits ? br : bv))
                return fail(buffer, depth, at, "a count wait is run by a pipe that is not the pipe that waits");
            if (br_waits ? bv_count_ > br_count_ : br_count_ + br_offset_ > bv_count_)
                return true;
            return fail(buffer, depth, at, std::string(br_waits ? "BR waits for BV, which" : "BV waits for BR, which") +
                        " never advances its count that far");
        }
        default:
            return fail(buffer, depth, at, "count operation " + std::to_string(op) + " has no rule in StreamWalk.hpp");
        }
    }

    Resolve resolve_;
    std::vector<Buffer> active_;
    std::string error_;
    uint32_t selected_ = both;
    bool binning_disabled_ = false;
    uint64_t words_ = 0, nested_ = 0;
    uint64_t bv_count_ = 0, br_count_ = 0, br_offset_ = 0; // CP_BV_BR_COUNT_OPS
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
