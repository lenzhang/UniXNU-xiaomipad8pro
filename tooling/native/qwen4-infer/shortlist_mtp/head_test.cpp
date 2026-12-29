// SPDX-License-Identifier: GPL-2.0-or-later
#include "head.hpp"

#include <cassert>
#include <cmath>
#include <iostream>
#include <numeric>
#include <random>
#include <stdexcept>

using namespace qwen4::mtp;

static void packing() {
    Hidden w, h;
    std::mt19937 rng(4);
    std::uniform_real_distribution<float> f(-1, 1);
    for (std::size_t i = 0; i < width; ++i) {
        w[i] = f(rng);
        h[i] = f(rng);
    }
    auto packed = PackedRow::pack(w);
    // Independent scalar quantization without bit packing.
    float ref = 0;
    for (std::size_t i = 0; i < width; i += 64) {
        float peak = 0;
        for (auto j = i; j < i + 64; ++j)
            peak = std::max(peak, std::abs(w[j]));
        float group = 0;
        for (auto j = i; j < i + 64; ++j)
            group += std::round(w[j] / (peak / 31)) * h[j];
        ref += group * (peak / 31);
    }
    assert(std::abs(packed.dot(h) - ref) < 1e-4);
    assert(PackedRow::pack({}).dot(h) == 0);
}

static void exact_fallback() {
    unsigned reads = 0;
    FullHead full([&](Id id, Hidden &row) {
        ++reads;
        row = {};
        row[id] = 31;
        row[63] = 0.1f * id; // smaller than a draft quantization step
    }, 5);
    Shortlist list(full, {3, 2, 3, 1});
    assert(list.size() == 3 && reads == 3);
    Hidden h{};
    h[3] = 1;
    assert(list.draft(h)[0].id == 3 && reads == 3);
    h[4] = 2;
    assert(list.draft(h)[0].id == 3);
    assert(!list.contains(4) && list.logit(4, h) == 62 && reads == 4);
    assert(list.draft(h, 4)[0].id == 4);
    Hidden tiny{};
    tiny[63] = 1;
    assert(list.draft(tiny)[0].id == 1); // quantized tie, smallest ID
    const auto before = reads;
    auto exact = full.verify({h, tiny, Hidden{}});
    assert(reads == before + full.size());
    assert(exact[0].id == 4 && exact[0].logit == 62);
    assert(exact[1].id == 4 && exact[1].logit == 0.4f);
    assert(exact[2].id == 0);
    assert(Shortlist(full, {}).draft(h)[0].id == 4);
    try { list.logit(5, h); assert(false); }
    catch (const std::out_of_range &) {}
}

static void production_dimensions() {
    std::vector<Id> ids(Shortlist::large);
    std::iota(ids.begin(), ids.end(), vocabulary - Shortlist::large);
    FullHead full([](Id id, Hidden &row) {
        row = {};
        row.back() = static_cast<float>(id);
    });
    static_assert(Shortlist::tile_rows * sizeof(PackedRow) < (4u << 20));
    Hidden h{};
    h.back() = 1;
    for (auto n : {Shortlist::small, Shortlist::large}) {
        Shortlist list(full, ids, n);
        assert(list.weight_bytes() == 1664 * n);
        auto top = list.draft(h, 2);
        assert(top[0].id == ids[n - 1] && top[1].id == ids[n - 2]);
        std::cout << n << " packed rows: " << list.weight_bytes() << " bytes\n";
    }
}

static void full_vocabulary() {
    // Within the shortlist a quantized tie reverses the winner. A second
    // query has an off-list winner in the final vocabulary row.
    Id reads = 0;
    FullHead full([&](Id id, Hidden &row) {
        ++reads;
        row = {};
        row[0] = 31;
        if (id == 1 || id == 2)
            row[1] = 0.125f * id;
        if (id == vocabulary - 1)
            row.back() = 1;
    });
    Shortlist list(full, {1, 2});
    std::vector<Hidden> h(2);
    h[0][1] = h[1].back() = 1;
    auto proposals = list.draft_batch(h, 1);
    assert(proposals[0][0].id == 1 && proposals[1][0].id == 1);
    reads = 0;
    auto exact = full.verify(h);
    assert(reads == vocabulary);
    assert(exact[0].id == 2 && exact[0].logit == 0.25f);
    assert(exact[1].id == vocabulary - 1 && exact[1].logit == 1);
}

int main() {
    packing();
    exact_fallback();
    production_dimensions();
    full_vocabulary();
    std::cout << "head: 4 passed\n";
}
