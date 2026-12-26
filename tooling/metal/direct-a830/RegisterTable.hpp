/* SPDX-License-Identifier: MIT */
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace piano::a830::detail {

// What the 3D registers hold at one point of a stream, one entry per register. An entry carries the number of
// the stream that wrote it, so a new stream knows no register without clearing the table, and the group
// (one bit, 0: none) that wrote it. A write over another group's register marks that group clobbered: it must
// be written again although its own input is unchanged.
class RegisterTable {
public:
    using Groups = uint8_t;
    static constexpr uint32_t first = 0x8000, count = 0x4000; // GRAS, RB, VPC, PC, VFD, SP, TPL1, HLSQ

    static void require(uint32_t reg, size_t registers)
    {
        if (reg < first || registers > count || reg - first > count - registers)
            throw std::logic_error("not a 3D register");
    }

    void begin()
    {
        clobbered_ = 0;
        if (++stream_ >> 24) {
            entries_.fill(0);
            stream_ = 1;
        }
    }

    // Nothing when this stream has not written `reg`.
    std::optional<uint32_t> find(uint32_t reg) const
    {
        require(reg, 1);
        const uint64_t entry = entries_[reg - first];
        return entry >> 40 == stream_ ? std::optional(uint32_t(entry)) : std::nullopt;
    }

    // Writes one run of registers and answers whether a word must be sent: a run whose values this group
    // has already sent changes nothing.
    bool write(uint32_t reg, std::span<const uint32_t> values, Groups group)
    {
        require(reg, values.size());
        return write(&entries_[reg - first], values.data(), uint32_t(values.size()), tag(group));
    }

    // Copies finished packets to `out`, which has room for all of them: the register writes that change a
    // register, and every command (PKT7). The caller vouches for the packets: whole ones, of registers that
    // passed require().
    uint32_t* copy(std::span<const uint32_t> packets, Groups group, uint32_t* out)
    {
        const uint64_t mark = tag(group);
        for (const uint32_t *packet = packets.data(), *end = packet + packets.size(); packet != end;) {
            const uint32_t header = *packet;
            const bool registers = header >> 28 == 4;
            const uint32_t payload = registers ? header & 0x7f : header & 0x3fff;
            if (!registers || write(&entries_[(header >> 8 & 0x3ffff) - first], packet + 1, payload, mark))
                out = std::copy_n(packet, payload + 1, out);
            packet += payload + 1;
        }
        return out;
    }

    bool clobbered(Groups group) const { return clobbered_ & group; }
    void clear_clobbered(Groups group) { clobbered_ &= Groups(~group); }

private:
    uint64_t tag(Groups group) const { return uint64_t(stream_) << 40 | uint64_t(group) << 32; }

    bool write(uint64_t* entry, const uint32_t* values, uint32_t registers, uint64_t mark)
    {
        uint32_t same = 0;
        while (same < registers && entry[same] == (mark | values[same]))
            ++same;
        if (same == registers)
            return false;
        for (uint32_t i = same; i < registers; ++i) {
            const uint64_t old = entry[i];
            if (old >> 40 == stream_)
                clobbered_ |= Groups(old >> 32) & Groups(~(mark >> 32));
            entry[i] = mark | values[i];
        }
        return true;
    }

    uint32_t stream_ = 0; // below 2^24
    Groups clobbered_ = 0;
    std::array<uint64_t, count> entries_{};
};

// Tables between streams: as many as streams were encoded at the same time.
class RegisterTables {
public:
    class Lease {
    public:
        explicit Lease(RegisterTables& pool) : pool_(pool), table_(pool.take()) { table_->begin(); }
        ~Lease() { pool_.give(std::move(table_)); }
        Lease(const Lease&) = delete;
        Lease& operator=(const Lease&) = delete;
        RegisterTable* operator->() const { return table_.get(); }

    private:
        RegisterTables& pool_;
        std::unique_ptr<RegisterTable> table_;
    };

private:
    std::unique_ptr<RegisterTable> take()
    {
        {
            std::lock_guard guard(mutex_);
            if (!free_.empty()) {
                auto table = std::move(free_.back());
                free_.pop_back();
                return table;
            }
        }
        return std::make_unique<RegisterTable>();
    }

    void give(std::unique_ptr<RegisterTable> table) noexcept
    {
        std::lock_guard guard(mutex_);
        try {
            free_.push_back(std::move(table));
        } catch (const std::bad_alloc&) {
            // The pool is optional.
        }
    }

    std::mutex mutex_;
    std::vector<std::unique_ptr<RegisterTable>> free_;
};

} // namespace piano::a830::detail
