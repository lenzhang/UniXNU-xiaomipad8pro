/* SPDX-License-Identifier: MIT */
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <queue>
#include <span>
#include <stdexcept>
#include <utility>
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
    bool operator==(const HandleRow&) const = default;
};
static_assert(sizeof(HandleRow) == 16);

// The length of the table of ROWS (distinct IDs, each of a slot of its own above zero): the shortest
// power of two in which no two of them, nor row zero, share a row. It is one bit more than the longest
// run of low bits two of the slots agree in, so it follows from the slots of the rows and not from
// their number: 2 rows can need as many as the highest slot ever given out at the same time as theirs.
// 32 rows spread at random over 4,096 live IDs take 1,024 in the median and 8,192 (128 KiB) at worst, which
// is why a table is shared (HandleTables). Throws, before anything of that size exists, when the table
// would be larger than MAX_BYTES.
inline size_t handle_table_rows(std::span<const HandleRow> rows, uint64_t max_bytes)
{
    // Slots that agree in their low bits are neighbours once the bits are reversed; row zero is slot 0.
    std::vector<uint32_t> slots(1);
    slots.reserve(rows.size() + 1);
    for (const auto& row : rows)
        slots.push_back(__builtin_bitreverse32(uint32_t(row.id)));
    std::ranges::sort(slots);
    unsigned bits = 0;
    for (size_t i = 1; i < slots.size(); ++i) {
        const uint32_t differ = slots[i] ^ slots[i - 1];
        if (!differ)
            throw std::invalid_argument("argument-buffer resource IDs without a slot of their own");
        bits = std::max(bits, unsigned(std::countl_zero(differ)) + 1);
    }
    const uint64_t count = uint64_t(1) << bits;
    if (count > max_bytes / sizeof(HandleRow))
        throw std::length_error("argument-buffer resource table exceeds its buffer range");
    return size_t(count);
}

// TABLE (handle_table_rows(ROWS) long, of any content) becomes the table of ROWS.
inline void write_handle_table(std::span<HandleRow> table, std::span<const HandleRow> rows)
{
    std::ranges::fill(table, HandleRow{});
    for (const auto& row : rows)
        table[uint32_t(row.id) & (table.size() - 1)] = row;
}

// The tables one pass or submission has uploaded, so that its draws and dispatches of the same
// resident set read one copy. A draw brings at most two sets per stage: four are kept.
template <class Table>
class HandleTables {
public:
    // The table of ROWS: a kept one, or MAKE()'s.
    template <class Make>
    Table get(std::span<const HandleRow> rows, Make make)
    {
        for (const auto& [kept, table] : kept_)
            if (table && std::ranges::equal(kept, rows))
                return *table;
        auto& [kept, table] = kept_[next_];
        table = make();
        kept.assign(rows.begin(), rows.end());
        next_ = (next_ + 1) % kept_.size();
        return *table;
    }

private:
    std::array<std::pair<std::vector<HandleRow>, std::optional<Table>>, 4> kept_;
    size_t next_ = 0;
};

// What an ID names. A shader looks each kind up in a table of its own, so each has its own slots: every
// draw that uses argument-buffer samplers gets the table of all live ones (Metal declares no residency for
// samplers), and it stays short because no texture takes a slot between them.
enum class HandleKind : uint8_t { texture, sampler, function_table };

// The slots of the live IDs of a process, lowest free one first. A multiple of 64 is never given out:
// row zero is taken, so one such slot alone would need a table longer than the power of two it divides by.
// Generations count over all kinds, and wrap after 2^32 IDs: an ID that old names an object long gone, which
// Metal leaves undefined, and refusing IDs instead would stop a long-lived process (WindowServer).
class HandleSlots {
public:
    uint64_t take(HandleKind kind)
    {
        std::lock_guard lock(mutex_);
        auto& [free, next] = kinds_[size_t(kind)];
        uint32_t slot = next;
        if (free.empty()) {
            next += next % 64 == 63 ? 2 : 1;
        } else {
            slot = free.top();
            free.pop();
        }
        if (!++generation_)
            ++generation_;
        return uint64_t(generation_) << 32 | slot;
    }
    void give(HandleKind kind, uint64_t id)
    {
        std::lock_guard lock(mutex_);
        kinds_[size_t(kind)].free.push(uint32_t(id));
    }

private:
    struct Slots {
        std::priority_queue<uint32_t, std::vector<uint32_t>, std::greater<>> free;
        uint32_t next = 1;
    };
    std::mutex mutex_;
    std::array<Slots, 3> kinds_;
    uint32_t generation_ = 0;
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
            slots().give(kind_, id_);
    }
    uint64_t get(HandleKind kind)
    {
        std::call_once(once_, [&] { id_ = slots().take(kind_ = kind); });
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
    HandleKind kind_{};
    uint64_t id_ = 0;
};

} // namespace piano::a830
