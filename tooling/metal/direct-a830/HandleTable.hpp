/* SPDX-License-Identifier: MIT */
#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <queue>
#include <span>
#include <stdexcept>
#include <vector>

namespace piano::a830 {

// How a shader resolves an ID it loaded from an argument buffer (the translator's
// HandleDomain::SlottedTable). An ID is {generation, slot} (high, low word). The table of a draw or
// dispatch has a power of two of rows and holds an ID at its slot modulo that count: the shader reads
// that one row and takes its element where the row's whole ID is its own. Everything else is row
// zero's or an empty row's: element zero, the neutral resource. So an ID can vary per pixel, can sit
// in a buffer of the application's, and can outlive its object: a later object in the same slot has
// another generation.
struct HandleRow {
    uint64_t id;
    uint32_t element, flags;
};
static_assert(sizeof(HandleRow) == 16);

// The table of ROWS (distinct IDs, each of a slot of its own above zero): the shortest power of two
// in which no two of them, nor row zero, share a row. Slots are handed out lowest first, so it never
// passes twice the number of IDs alive in the process.
inline std::vector<HandleRow> handle_table(std::span<const HandleRow> rows)
{
    uint32_t last = 0;
    for (const auto& row : rows)
        last |= uint32_t(row.id);
    for (size_t count = std::bit_ceil(rows.size() + 1);; count *= 2) {
        std::vector<HandleRow> table(count);
        bool placed = true;
        for (const auto& row : rows) {
            auto& at = table[uint32_t(row.id) & (count - 1)];
            if (&at == table.data() || at.id) {
                placed = false;
                break;
            }
            at = row;
        }
        if (placed)
            return table;
        if (count > last)
            throw std::invalid_argument("argument-buffer resource IDs without a slot of their own");
    }
}

// The slots of the live IDs of a process.
class HandleSlots {
public:
    uint64_t take()
    {
        std::lock_guard lock(mutex_);
        uint32_t slot = next_;
        if (free_.empty()) {
            ++next_;
        } else {
            slot = free_.top();
            free_.pop();
        }
        if (!++generation_)
            ++generation_;
        return uint64_t(generation_) << 32 | slot;
    }
    void give(uint64_t id)
    {
        std::lock_guard lock(mutex_);
        free_.push(uint32_t(id));
    }

private:
    std::mutex mutex_;
    std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<>> free_;
    uint32_t next_ = 1, generation_ = 0;
};

// An object's ID: taken when it is first asked for, its slot given back with the object.
class HandleID {
public:
    HandleID() = default;
    HandleID(const HandleID&) = delete;
    HandleID& operator=(const HandleID&) = delete;
    ~HandleID()
    {
        if (id_)
            slots().give(id_);
    }
    uint64_t get()
    {
        std::call_once(once_, [&] { id_ = slots().take(); });
        return id_;
    }

private:
    // Never destroyed: objects outlive the exit handlers.
    static HandleSlots& slots()
    {
        static auto* slots = new HandleSlots;
        return *slots;
    }
    std::once_flag once_;
    uint64_t id_ = 0;
};

} // namespace piano::a830
