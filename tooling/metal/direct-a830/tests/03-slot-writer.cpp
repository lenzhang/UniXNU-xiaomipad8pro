/* SPDX-License-Identifier: MIT */
#include "tex/BindingTable.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>
#include <vector>

using namespace piano::a830::tex;

namespace {

constexpr TextureDescriptor sampled_words{
    0x20000, 0x140000, 0x1001, 0x3456, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12,
};
constexpr TextureDescriptor storage_words{
    0x30000, 0x160000, 0x1002, 0x5678, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1,
};
constexpr TextureDescriptor sampler_words{0x1234, 0x2345, 0x3456, 0x4567};
constexpr TableUse data_read{9, 0, 32, false};
constexpr TableUse data_write{9, 16, 64, true};

TextureDescriptor poison()
{
    TextureDescriptor words;
    words.fill(0xfeedface);
    return words;
}

void expect_rejected(std::span<TextureDescriptor> dst, std::span<const Slot> slots,
                     std::vector<TableUse>& uses)
{
    const std::vector<TextureDescriptor> saved_dst(dst.begin(), dst.end());
    const auto saved_uses = uses;
    try {
        materialize(dst, slots, uses);
        assert(false && "invalid bindings were accepted");
    } catch (const std::invalid_argument&) {
        assert(std::ranges::equal(dst, saved_dst));
        assert(uses == saved_uses);
    }
}

bool has_writer(std::span<const TableUse> uses, const TableUse& read)
{
    return std::ranges::any_of(uses, [&](const TableUse& use) {
        return use.write && use.root == read.root &&
               std::max(use.begin, read.begin) < std::min(use.end, read.end);
    });
}

void test_scatter_and_duplicates()
{
    auto padded_sampler = poison();
    std::ranges::copy_n(sampler_words.begin(), 4, padded_sampler.begin());
    const Slot storage{3, SlotKind::storage, storage_words, 0, 0, 0, {&data_write, 1}};
    const Slot sampler{0, SlotKind::sampler, padded_sampler, 0, 0, 0};
    const Slot sampled{6, SlotKind::sampled, sampled_words, 9, 0, 32};
    const std::array slots{storage, sampler, sampled};
    std::array<TextureDescriptor, 8> dst;
    dst.fill(poison());
    std::vector<TableUse> uses{{42, 0, 1, true}};
    materialize(dst, slots, uses);

    const std::array<TextureDescriptor, 8> expected{
        sampler_words, {}, {}, storage_words, {}, {}, sampled_words, {},
    };
    const std::array expected_uses{data_read, data_write};
    assert(dst == expected);
    assert(std::ranges::is_permutation(uses, expected_uses));
    assert(!has_writer(uses, {9, 0, 16, false}));
    assert(has_writer(uses, {9, 16, 32, false}));
    assert(!has_writer(uses, {9, 64, 65, false}));

    Slot alias = sampled;
    alias.index = 5;
    materialize(dst, std::array{storage, sampler, sampled, alias, storage}, uses);
    auto expected_alias = expected;
    expected_alias[5] = sampled_words;
    assert(dst == expected_alias);
    assert(std::ranges::is_permutation(uses, expected_uses));

    Slot conflict = storage;
    conflict.kind = SlotKind::sampled;
    expect_rejected(dst, std::array{storage, sampler, sampled, conflict}, uses);
    conflict = sampled;
    conflict.index = 8;
    expect_rejected(dst, std::array{storage, sampler, sampled, conflict}, uses);
}

void test_full_snapshot()
{
    const TableUse second_layer{9, 80, 112, false};
    const TableUse flags{9, 128, 144, false};
    const std::array sampled_ranges{data_read, second_layer, flags};
    const std::array paired_ranges{TableUse{21, 0, 32, false}, TableUse{21, 16, 32, true}};
    auto slots = std::array{
        Slot{6, SlotKind::sampled, sampled_words, 11, 64, 32, sampled_ranges},
        Slot{7, SlotKind::storage, sampled_words, 0, 0, 0, paired_ranges},
        Slot{3, SlotKind::storage, storage_words, 0, 0, 0, {&data_write, 1}},
        Slot{0, SlotKind::sampler, sampler_words, 0, 0, 0},
    };
    struct Snapshot {
        std::array<TextureDescriptor, 9> words;
        std::vector<TableUse> uses;
    };
    Snapshot snapshot;
    snapshot.words.fill(poison());
    const auto extent = binding_table_extent(slots);
    assert(extent == 8);
    auto dst = std::span(snapshot.words).first(extent);
    materialize(dst, slots, snapshot.uses);

    const std::array expected_words{
        sampler_words, TextureDescriptor{}, TextureDescriptor{}, storage_words,
        TextureDescriptor{}, TextureDescriptor{}, sampled_words, sampled_words, poison(),
    };
    const std::array expected_uses{data_read, data_write, second_layer, flags,
                                   paired_ranges[0], paired_ranges[1]};
    assert(snapshot.words == expected_words);
    assert(std::ranges::is_permutation(snapshot.uses, expected_uses));
    assert(!has_writer(snapshot.uses, {9, 0, 16, false}));
    assert(!has_writer(snapshot.uses, flags));

    const Snapshot previous = snapshot;
    auto new_sampler = sampler_words;
    new_sampler[3] ^= 1;
    slots.back().words = new_sampler;
    materialize(dst, slots, snapshot.uses);
    assert(snapshot.words[0] == new_sampler);
    assert(std::ranges::equal(std::span(snapshot.words).subspan(1),
                              std::span(previous.words).subspan(1)));
    assert(snapshot.uses == previous.uses);
    assert(previous.words == expected_words);
    assert(std::ranges::is_permutation(previous.uses, expected_uses));

    Slot duplicate = slots.front();
    auto duplicate_ranges = sampled_ranges;
    duplicate.ranges = duplicate_ranges;
    materialize(dst, std::array{slots[0], slots[1], slots[2], slots[3], duplicate}, snapshot.uses);
    assert(snapshot.uses == previous.uses);
    duplicate_ranges.back().begin = duplicate_ranges.back().end;
    expect_rejected(dst, std::array{slots[0], slots[1], slots[2], slots[3], duplicate}, snapshot.uses);
    assert(snapshot.words.back() == poison());
}

void test_buffer_sampler_and_empty_root()
{
    const TableUse border{37, 64, 128, false};
    const Slot sampler{0, SlotKind::sampler, sampler_words, 0, 0, 0, {&border, 1}};
    const Slot buffer{1, SlotKind::buffer, storage_words, 9, 64, 128};
    const Slot sampled{2, SlotKind::sampled, sampled_words, 9, 32, 64};
    std::array<TextureDescriptor, 3> dst;
    std::vector<TableUse> uses;
    materialize(dst, std::array{sampler, buffer, sampled}, uses);
    const std::array expected_uses{border, TableUse{9, 64, 128, false},
                                  TableUse{9, 64, 128, true}, TableUse{9, 32, 64, false}};
    assert(dst[0] == sampler_words && dst[1] == storage_words && dst[2] == sampled_words);
    assert(std::ranges::is_permutation(uses, expected_uses));
    assert(!has_writer(uses, border));

    Slot invalid = buffer;
    invalid.end = invalid.begin - 1;
    expect_rejected(dst, std::array{sampler, invalid}, uses);
    invalid = buffer;
    invalid.kind = static_cast<SlotKind>(255);
    expect_rejected(dst, std::array{sampler, invalid}, uses);
    const TableUse empty_border{37, 128, 128, false};
    invalid = sampler;
    invalid.ranges = {&empty_border, 1};
    expect_rejected(dst, std::array{invalid, buffer}, uses);

    assert(binding_table_extent({}) == 0);
    if constexpr (sizeof(std::size_t) > sizeof(uint32_t)) {
        const Slot last{std::numeric_limits<uint32_t>::max(), SlotKind::sampled,
                        sampled_words, 9, 0, 32};
        assert(binding_table_extent(std::array{last}) == (uint64_t{1} << 32));
    }
    materialize(dst, {}, uses);
    assert(uses.empty());
    assert(std::ranges::all_of(dst, [](const auto& words) { return words == TextureDescriptor{}; }));
}

} // namespace

int main()
{
    test_scatter_and_duplicates();
    test_full_snapshot();
    test_buffer_sampler_and_empty_root();
}
