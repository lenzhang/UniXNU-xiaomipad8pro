/* SPDX-License-Identifier: MIT */
#pragma once

#include "AdrenoPM4.h"
#include "WordStream.hpp"
#include "pm4.hpp"

#include <cstdint>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <vector>

namespace piano::a830::detail {

inline uint32_t pm4_header(Packet packet)
{
    uint32_t header;
    const auto count = uint32_t(packet.payload.size());
    const auto status = packet.register_write ? AdrenoPM4Type4(packet.id, count, &header) :
                                                AdrenoPM4Type7(packet.id, count, &header);
    if (status != AdrenoPM4Success)
        throw std::logic_error("unrepresentable PM4 packet");
    return header;
}

inline void append_pm4(std::vector<uint32_t>& words, Packet packet)
{
    words.push_back(pm4_header(packet));
    words.insert(words.end(), packet.payload.begin(), packet.payload.end());
}

inline void append_pm4(WordStream& words, Packet packet)
{
    words.packet(pm4_header(packet), packet.payload.data(), packet.payload.size());
}

// A packet producer can target the wire image or a consumer that already knows
// the packet kind, register/opcode, and payload extent.
class PacketWriter {
public:
    using Consumer = void (*)(void*, Packet);

    PacketWriter(void* context, Consumer consume) : context_(context), consume_(consume) {}

    explicit PacketWriter(std::vector<uint32_t>& words)
        : PacketWriter(&words, [](void* context, Packet packet) {
            append_pm4(*static_cast<std::vector<uint32_t>*>(context), packet);
        }) {}

    void registers(uint32_t reg, std::span<const uint32_t> values) const
    {
        consume_(context_, {true, reg, values});
    }

    void packet(uint32_t opcode, std::initializer_list<uint32_t> values = {}) const
    {
        consume_(context_, {false, opcode, values});
    }

private:
    void* context_;
    Consumer consume_;
};

} // namespace piano::a830::detail
