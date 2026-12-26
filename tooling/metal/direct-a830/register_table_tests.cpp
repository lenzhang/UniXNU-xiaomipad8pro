// SPDX-License-Identifier: MIT
// RegisterTable, StateBlockWriter and FinishedStates: the containers behind a draw stream's finished registers.
#include "StateBlock.hpp"

#include <cstdio>
#include <string>
#include <thread>

using namespace piano::a830::detail;

namespace {

void require(bool holds, const char* what)
{
    if (!holds)
        throw std::runtime_error(what);
}

std::vector<uint32_t> copied(RegisterTable& table, std::span<const uint32_t> packets, RegisterTable::Groups group)
{
    std::vector<uint32_t> out(packets.size());
    out.resize(size_t(table.copy(packets, group, out.data()) - out.data()));
    return out;
}

void table()
{
    const auto table = std::make_unique<RegisterTable>();
    constexpr uint32_t reg = 0x8100;
    const std::array<uint32_t, 2> a{1, 2}, b{1, 3};
    table->begin();
    require(!table->find(reg), "a new stream knows no register");
    require(table->write(reg, a, 1) && !table->write(reg, a, 1), "only a change is written");
    require(table->write(reg, b, 1) && table->find(reg + 1) == 3u, "the last value stays");
    require(!table->clobbered(1), "a group's own write leaves it whole");
    require(table->write(reg + 1, std::span(a).first(1), 2) && table->clobbered(1) && !table->clobbered(2),
            "a write over another group's register marks that group");
    table->clear_clobbered(1);
    require(!table->clobbered(1), "until it has written again");
    require(table->write(reg, b, 0) && table->clobbered(3), "a write of no group marks both");
    table->write(reg, a, 1);
    table->begin();
    require(!table->clobbered(3) && !table->find(reg) && table->write(reg, b, 2) && !table->clobbered(3),
            "the next stream starts without the registers and marks of the last");

    // Finished packets: two register writes, a command between them.
    std::vector<uint32_t> packets;
    append_pm4(packets, {true, reg, b});
    const size_t first = packets.size();
    append_pm4(packets, {false, 0x26, {}});
    append_pm4(packets, {true, reg + 8, a});
    require(copied(*table, packets, 2) == std::vector(packets.begin() + ptrdiff_t(first), packets.end()),
            "a copy leaves out the write that changes nothing");
    require(copied(*table, packets, 2) == std::vector(packets.begin() + ptrdiff_t(first), packets.begin() + ptrdiff_t(first) + 1),
            "and keeps every command");

    for (const auto& [at, count] : {std::pair(RegisterTable::first - 1, 1u),
                                    std::pair(RegisterTable::first + RegisterTable::count - 1, 2u)})
        try {
            RegisterTable::require(at, count);
            throw 0;
        } catch (const std::logic_error&) {
        }

    // 2^24 streams later the numbers start again: nothing of the first round may be found.
    const auto old = std::make_unique<RegisterTable>();
    old->begin();
    old->write(reg, a, 1);
    for (uint32_t i = 1; i < 1u << 24; ++i)
        old->begin();
    require(!old->find(reg), "a stream number that comes again finds nothing");
}

void block()
{
    StateBlockWriter writer([](uint32_t reg, bool sysmem) { return reg != 0x9001 && !(sysmem && reg == 0x9003); }, true);
    writer.registers(0x9000, std::array<uint32_t, 4>{10, 11, 12, 13});
    writer.end_segment();
    writer.address(0x9100, 7);
    writer.end_segment();
    const auto block = writer.finish();
    std::vector<uint32_t> want;
    append_pm4(want, {true, 0x9000, std::array<uint32_t, 1>{10}});
    append_pm4(want, {true, 0x9002, std::array<uint32_t, 1>{12}});
    require(std::ranges::equal(block.segment(0), want), "a block holds its producer's registers only");
    require(block.addresses.size() == 1 && block.addresses[0].source == 7 &&
            block.addresses[0].word + 2 == block.words.size(), "a block names the place of an address");
    try {
        writer.packets().packet(0x26);
        throw 0;
    } catch (const std::logic_error&) {
    }
}

struct Counted {
    explicit Counted(int value) : value(value) { ++live; }
    Counted(const Counted& other) : value(other.value) { ++live; }
    ~Counted() { --live; }
    int value;
    static std::atomic<int> live;
};
std::atomic<int> Counted::live{0};

void states()
{
    constexpr int kept = 8, threads = 4;
    for (int round = 0; round < 500; ++round) {
        FinishedStates<Counted, kept> list;
        std::array<std::array<const Counted*, kept>, threads> seen{};
        std::atomic<int> ready{0}, wrong{0};
        std::vector<std::thread> workers;
        for (int t = 0; t < threads; ++t)
            workers.emplace_back([&, t] {
                ++ready;
                while (ready != threads) {}
                for (int value = 0; value < kept; ++value) {
                    FinishedStates<Counted, kept>::Spare spare;
                    const auto& entry = list.get([&](const Counted& c) { return c.value == value; },
                                                 [&] { return Counted(value); }, spare);
                    wrong += entry.value != value || spare;
                    seen[size_t(t)][size_t(value)] = &entry;
                }
            });
        for (auto& worker : workers)
            worker.join();
        require(!wrong && Counted::live == kept, "threads leave one of each state");
        for (const auto& other : seen)
            require(other == seen[0], "and all have the same");
        {
            FinishedStates<Counted, kept>::Spare spare;
            const auto& over = list.get([](const Counted& c) { return c.value == kept; }, [] { return Counted(kept); }, spare);
            require(spare.get() == &over && over.value == kept && Counted::live == kept + 1, "a full list keeps no more");
        }
        require(Counted::live == kept, "the spare belongs to its caller");
    }
    require(Counted::live == 0, "the list takes its states with it");
}

} // namespace

int main()
{
    try {
        table();
        block();
        states();
        std::puts("PASS register-table");
        return 0;
    } catch (const std::exception& error) {
        std::printf("FAIL register-table: %s\n", error.what());
    } catch (int) {
        std::puts("FAIL register-table: a wrong use is not refused");
    }
    return 1;
}
