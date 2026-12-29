// SPDX-License-Identifier: GPL-2.0-or-later
#include "arena.hpp"

#include <array>
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

using namespace qwen4::kv;

static void aligned_io() {
    unsigned calls = 0;
    WriteBudget budget(3 * page_bytes);
    Arena arena(std::getenv("TMPDIR"), budget,
                [&](bool, std::uint64_t offset, const void *p, std::size_t bytes) {
                    assert(offset % 4096 == 0 && bytes % 4096 == 0);
                    assert(reinterpret_cast<std::uintptr_t>(p) % 4096 == 0);
                    ++calls;
                });
    alignas(4096) std::array<char, 8192> data{};
    data.back() = 42;
    assert(arena.append(data.data(), 4096));
    assert(arena.append(data.data(), 8192));
    data.back() = 0;
    arena.read(8192, data.data(), 4096);
    assert(data[4095] == 42);
    try { arena.read(1, data.data(), 4096); assert(false); }
    catch (const std::invalid_argument &) {}
    try { arena.append(data.data(), 4128); assert(false); }
    catch (const std::invalid_argument &) {}
    try { arena.read(0, data.data() + 1, 4096); assert(false); }
    catch (const std::invalid_argument &) {}
    try { arena.read(12288, data.data(), 4096); assert(false); }
    catch (const std::out_of_range &) {}
    assert(!arena.append(data.data(), 4096));
    assert(calls == 3 && arena.size() == 12288);
}

static void daily_budget() {
    std::int64_t day = 4;
    auto clock = [&] { return day; };
    WriteBudget budget(100, {4, 20}, clock);
    assert(budget.reserve(80));
    WriteBudget resumed(100, budget.usage(), clock);
    --day;
    assert(!resumed.reserve(1));
    day = 5;
    assert(resumed.reserve(100));
    assert(!resumed.reserve(UINT64_MAX));
    WriteBudget defaults;
    assert(defaults.reserve(20'000'000'000ULL) && !defaults.reserve(1));
}

int main() {
    aligned_io();
    daily_budget();
    std::cout << "arena: 2 passed\n";
}
