/* SPDX-License-Identifier: MIT */
#pragma once

#include "PacketWriter.hpp"
#include "RegisterTable.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace piano::a830::detail {

// Finished register writes (PKT4) of state that does not change between draws. They are encoded once and
// copied into every stream that needs them (RegisterTable::copy), so a block has no GPU address and no job
// refers to it. GPU addresses are not part of it: shader code and private memory move. A block names the
// places of its addresses and each stream fills in its own.
struct StateBlock {
    struct Address {
        uint32_t word;  // the low half's place in words, the high half follows
        uint8_t source; // whose address, the producer's numbering
    };
    std::vector<uint32_t> words;
    std::vector<uint32_t> ends; // per segment; a producer writes per-draw packets between two segments
    std::vector<Address> addresses;

    std::span<const uint32_t> segment(size_t i, std::span<const uint32_t> from) const
    {
        const uint32_t begin = i ? ends[i - 1] : 0;
        return from.subspan(begin, ends[i] - begin);
    }
    std::span<const uint32_t> segment(size_t i) const { return segment(i, words); }
};

class StateBlockWriter {
public:
    // Selects the registers the block holds; the others belong to another producer of the same stream.
    using Keep = bool (*)(uint32_t reg, bool sysmem);
    explicit StateBlockWriter(Keep keep = nullptr, bool sysmem = false) : keep_(keep), sysmem_(sysmem) {}
    StateBlockWriter(const StateBlockWriter&) = delete;
    StateBlockWriter& operator=(const StateBlockWriter&) = delete;

    PacketWriter packets()
    {
        return {this, [](void* context, Packet packet) {
            if (!packet.register_write)
                throw std::logic_error("a state block holds register writes only");
            static_cast<StateBlockWriter*>(context)->registers(packet.id, packet.payload);
        }};
    }

    void registers(uint32_t reg, std::span<const uint32_t> values)
    {
        const auto kept = [&](size_t i) { return !keep_ || keep_(reg + uint32_t(i), sysmem_); };
        for (size_t first = 0, end; first < values.size(); first = end) {
            for (end = first; end < values.size() && kept(end); ++end) {}
            if (end == first) {
                ++end;
                continue;
            }
            RegisterTable::require(reg + uint32_t(first), end - first);
            append_pm4(block_.words, {true, reg + uint32_t(first), values.subspan(first, end - first)});
        }
    }

    void address(uint32_t reg, uint8_t source)
    {
        registers(reg, std::array<uint32_t, 2>{});
        block_.addresses.push_back({uint32_t(block_.words.size()) - 2, source});
    }

    void end_segment() { block_.ends.push_back(uint32_t(block_.words.size())); }
    StateBlock finish() { return std::move(block_); }

private:
    Keep keep_;
    bool sysmem_;
    StateBlock block_;
};

// The finished states of one owner. Any thread reads the list without a lock; the first to need a state
// adds it. Two threads that need a new one at the same time both build it and one of them wins. An entry
// stays until the list goes, so a reference is good for as long as its reader holds the owner. A full list
// takes no more: `spare` then holds the state the caller asked for.
template<class Entry, uint32_t Capacity>
class FinishedStates {
    struct Node {
        Entry entry;
        uint32_t position = 0;
        const Node* next = nullptr;
    };

public:
    using Spare = std::unique_ptr<const Entry>;

    FinishedStates() = default;
    FinishedStates(const FinishedStates&) = delete;
    FinishedStates& operator=(const FinishedStates&) = delete;
    ~FinishedStates()
    {
        for (const Node* node = head_.load(std::memory_order_acquire); node;)
            delete std::exchange(node, node->next);
    }

    template<class Match, class Build>
    const Entry& get(Match match, Build build, Spare& spare)
    {
        const Node* head = head_.load(std::memory_order_acquire);
        for (const Node* node = head; node; node = node->next)
            if (match(node->entry))
                return node->entry;
        if (head && head->position + 1 >= Capacity) {
            spare = std::make_unique<const Entry>(build());
            return *spare;
        }
        auto made = std::make_unique<Node>(Node{build()});
        for (;;) {
            made->next = head;
            made->position = head ? head->position + 1 : 0;
            if (head_.compare_exchange_weak(head, made.get(), std::memory_order_acq_rel, std::memory_order_acquire))
                return made.release()->entry;
            for (const Node* node = head; node != made->next; node = node->next)
                if (match(node->entry))
                    return node->entry;
        }
    }

private:
    std::atomic<const Node*> head_{nullptr};
};

} // namespace piano::a830::detail
