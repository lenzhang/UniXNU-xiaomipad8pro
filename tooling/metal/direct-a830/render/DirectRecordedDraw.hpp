// SPDX-License-Identifier: MIT
#pragma once

#include "../PacketWriter.hpp"
#include "../WordStream.hpp"
#include "../vfd/DirectVfdPm4.hpp"
#include "DirectRenderEngine.hpp"

#include "adreno_common.xml.h"
#include "adreno_pm4.xml.h"
#include "freedreno_pm4.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

// A draw of an indirect command buffer whose command a shader may still write when the draw is encoded. The command's
// record (c179/direct/DirectICBRecord.inc) holds operands: addresses, sizes, counts. The packets are the driver's, in
// memory no shader is given, and the command processor copies the operands into them when it gets there. So a record
// chooses what is drawn and never what the command processor runs.
namespace piano::a830::render {

// The packets of one command: its vertex buffers, a draw of primitives and an indexed draw, one of which has no
// instances. They are a buffer of their own, which the draw buffer calls: the command processor fetches a buffer ahead
// of running it and would not see a change to the one it is in, nor to one that the primary buffer calls. The call at
// this level follows tu_draw_memory of yzddmr6/onepluspad-2pro-macos 8ba1bacd (tests/slim-bundles/UPSTREAM.md), which
// runs on this GPU.
class RecordedPackets {
public:
    // `strides` is read at the layout's buffers.
    RecordedPackets(const RecordedDraw& draw, const vfd::FetchLayout& layout,
                    std::span<const uint32_t, vfd::kMaxBindings> strides, bool provoking_vertex_last)
    {
        using namespace vfd;
        if (draw.own_buffers) {
            for (uint32_t i = 0; i < uint32_t(std::bit_width(layout.buffers)); ++i) {
                const uint32_t at = registers(kRegVfdVertexBuffer + 4 * i, 3);
                const bool bound = layout.buffers >> i & 1;
                if (bound) {
                    const size_t buffer = record_buffer(false, i);
                    copy(at, buffer);
                    copy(at + 1, buffer + 4);
                    copy(at + 2, record_extent(false, i));
                }
                words_[registers(kRegVfdVertexBuffer + 4 * i + 3, 1)] =
                    bound && !(layout.constant_step >> i & 1) ? strides[i] : 0u;
            }
        }
        const uint32_t last = provoking_vertex_last ? 2 : 0;
        for (const uint32_t reg : {kRegPcCntl, kRegVpcPcCntl})
            copy(registers(reg, 1), operand(offsetof(RecordOperands, restarts)), last);
        copy(registers(kRegPcRestartIndex, 1), operand(offsetof(RecordOperands, restart_index)));
        const uint32_t base = registers(kRegVfdIndexOffset, 2);
        copy(base, operand(offsetof(RecordOperands, base_vertex)));
        copy(base + 1, operand(offsetof(RecordOperands, base_instance)));

        // The initiators of points, which a record's topologies count from.
        constexpr uint32_t points = CP_DRAW_INDX_OFFSET_0_PRIM_TYPE(DI_PT_POINTLIST) |
                                    CP_DRAW_INDX_OFFSET_0_VIS_CULL(USE_VISIBILITY);
        if (draw.plain) {
            const uint32_t at = packet(CP_DRAW_INDX_OFFSET, 3);
            counts(at, offsetof(RecordOperands, plain), points | CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_AUTO_INDEX));
        }
        if (draw.indexed) {
            const uint32_t at = packet(CP_DRAW_INDX_OFFSET, 7);
            counts(at, offsetof(RecordOperands, indexed), points | CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_DMA) |
                                                              CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(INDEX4_SIZE_16_BIT));
            const size_t indices = operand(offsetof(RecordOperands, indices));
            copy(at + 4, indices);
            copy(at + 5, indices + 4);
            copy(at + 6, operand(offsetof(RecordOperands, index_limit)));
        }
        packets_ = uint32_t(words_.size());
        // What some operands are added to follows the packets: the command processor adds from memory.
        for (auto& c : copies_)
            if (c.added) {
                words_.push_back(c.added);
                c.constant = uint32_t(words_.size() - 1);
            }
    }

    std::span<const uint32_t> words() const { return words_; }
    uint32_t packets() const { return packets_; } // of words(), those the command processor runs

    // Fills the packets at `to` from the record at `from`.
    void copy_operands(a830::detail::WordStream& out, uint64_t to, uint64_t from) const
    {
        for (const auto& c : copies_)
            copy_word(out, to + 4 * uint64_t(c.word), from + c.source, c.constant ? to + 4 * uint64_t(c.constant) : 0);
    }

    // *to = *from, or their sum with *added (the packet with two sources: Turnip's tu_clear_blit.cc).
    static void copy_word(a830::detail::WordStream& out, uint64_t to, uint64_t from, uint64_t added = 0)
    {
        const uint32_t payload[] = {0, uint32_t(to), uint32_t(to >> 32), uint32_t(from), uint32_t(from >> 32),
                                    uint32_t(added), uint32_t(added >> 32)};
        const size_t count = added ? 7 : 5;
        out.packet(pm4_pkt7_hdr(CP_MEM_TO_MEM, uint32_t(count)), payload, count);
    }

    // At most this many words copy a draw's operands: 31 buffers of two stages, each in its stage's data (address, size
    // and the address again) and its root table (twice the address, and the size), and the packets' own.
    static constexpr size_t max_copy_words = (2 * 31 * 10 + 31 * 3 + 16) * 8;

private:
    struct Copy {
        uint32_t word;
        size_t source;
        uint32_t added = 0, constant = 0;
    };
    static constexpr size_t operand(size_t field) { return record_operands + field; }
    void copy(uint32_t word, size_t source, uint32_t added = 0) { copies_.push_back({word, source, added}); }
    // Topology, instances and count, in the record and in the packet.
    void counts(uint32_t at, size_t field, uint32_t initiator)
    {
        copy(at, operand(field), initiator);
        copy(at + 1, operand(field + 4));
        copy(at + 2, operand(field + 8));
    }
    // Adds a packet of zeros and answers where its payload starts.
    uint32_t packet(uint32_t opcode, uint32_t payload) { return add(pm4_pkt7_hdr(opcode, payload), payload); }
    uint32_t registers(uint32_t reg, uint32_t count) { return add(pm4_pkt4_hdr(reg, count), count); }
    uint32_t add(uint32_t header, uint32_t payload)
    {
        words_.push_back(header);
        const auto at = uint32_t(words_.size());
        words_.resize(at + payload);
        return at;
    }

    std::vector<uint32_t> words_;
    std::vector<Copy> copies_;
    uint32_t packets_ = 0;
};

} // namespace piano::a830::render
