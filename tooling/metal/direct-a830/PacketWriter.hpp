/* SPDX-License-Identifier: MIT */
#pragma once

#include "AdrenoPM4.h"
#include "pm4.hpp"

#include <cstdint>
#include <initializer_list>
#include <span>
#include <stdexcept>
#include <vector>

namespace piano::a830::detail {

// A packet producer can target the wire image or a consumer that already knows
// the packet kind, register/opcode, and payload extent.
class PacketBuffer {
public:
    void clear()
    {
        packets_.clear();
        data_.clear();
    }

    void append(Packet packet)
    {
        packets_.push_back({packet.register_write, packet.id, uint32_t(packet.payload.size())});
        data_.insert(data_.end(), packet.payload.begin(), packet.payload.end());
    }

    template<class Fn>
    void each(Fn fn) const
    {
        auto data = std::span<const uint32_t>(data_);
        for (const auto& packet : packets_) {
            fn(Packet{packet.register_write, packet.id, data.first(packet.count)});
            data = data.subspan(packet.count);
        }
    }

private:
    struct Header {
        bool register_write;
        uint32_t id, count;
    };
    std::vector<Header> packets_;
    std::vector<uint32_t> data_;
};

inline void append_pm4(std::vector<uint32_t>& words, Packet packet)
{
    uint32_t header;
    const auto count = uint32_t(packet.payload.size());
    const auto status = packet.register_write ? AdrenoPM4Type4(packet.id, count, &header) :
                                                AdrenoPM4Type7(packet.id, count, &header);
    if (status != AdrenoPM4Success)
        throw std::logic_error("unrepresentable PM4 packet");
    words.push_back(header);
    words.insert(words.end(), packet.payload.begin(), packet.payload.end());
}

class PacketWriter {
public:
    using Consumer = void (*)(void*, Packet);

    PacketWriter(void* context, Consumer consume) : context_(context), consume_(consume) {}

    explicit PacketWriter(std::vector<uint32_t>& words)
        : PacketWriter(&words, [](void* context, Packet packet) {
            append_pm4(*static_cast<std::vector<uint32_t>*>(context), packet);
        }) {}

    explicit PacketWriter(PacketBuffer& packets)
        : PacketWriter(&packets, [](void* context, Packet packet) {
            static_cast<PacketBuffer*>(context)->append(packet);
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
