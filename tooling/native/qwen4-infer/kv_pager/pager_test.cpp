// SPDX-License-Identifier: GPL-2.0-or-later
#include "pager.hpp"

#include <algorithm>
#include <cassert>
#include <cstdlib>
#include <iostream>
#include <random>
#include <stdexcept>

using namespace qwen4::kv;

static Token sample(int value) {
    Token t{};
    for (std::size_t l = 0; l < layers; ++l) {
        for (int p = 0; p < 4; ++p) {
            t[l].planes[p].fill((value + l + p) % 127);
            t[l].scales[p] = static_cast<Half>(value + 10 * l + p);
        }
        t[l].pooled[0] = static_cast<Half>(value);
    }
    return t;
}

static void rollback_parity() {
    WriteBudget budget;
    Pager p(".", budget), direct(".", budget);
    for (int i = 0; i < 126; ++i) {
        p.append(sample(i));
        direct.append(sample(i));
    }
    {
        auto tx = p.checkpoint();
        p.append(sample(126));
        for (int i = 0; i < 300; ++i)
            p.append(sample(999));
        tx.rollback(1);
        try { tx.rollback(2); assert(false); }
        catch (const std::out_of_range &) {}
        Page page;
        BlockScales scales;
        assert(p.read(0, 31, page, scales) == 3);
        assert(page.planes[0][3] == Plane{} && scales[3] == Scales{});
        assert(p.select(0, {}).size() == 31);
        p.append(sample(127));
        tx.commit();
    }
    direct.append(sample(126));
    direct.append(sample(127));
    {
        auto tx = p.checkpoint();
        p.append(sample(200));
    }
    assert(p.size() == direct.size());
    for (std::size_t layer = 0; layer < layers; ++layer) {
        Query q{};
        q[0][0] = 1;
        const auto hits = p.select(layer, q);
        assert(hits.size() == 32 && hits.front().score == 127);
        for (int b = 0; b < 32; ++b) {
            Page a, c;
            BlockScales sa, sc;
            assert(p.read(layer, b, a, sa) == direct.read(layer, b, c, sc));
            assert(a.planes == c.planes && sa == sc);
        }
    }
}

static void bounds() {
    std::mt19937 rng(324);
    std::uniform_real_distribution<float> value(-1, 1);
    for (unsigned trial = 0; trial < 4096; ++trial) {
        Key k;
        Query q;
        for (auto &x : k)
            x = std::ldexp(value(rng), int(rng() % 41) - 25);
        for (auto &head : q)
            for (auto &x : head)
                x = std::ldexp(value(rng), int(rng() % 180) - 90);
        Scorer scorer(q);
        const auto range = scorer.bounds(summarize(k));
        assert(range.lower <= scorer.exact(k) && range.upper >= scorer.exact(k));
    }
}

static void exact_after_spill() {
    std::mt19937 rng(42);
    std::uniform_real_distribution<float> value(-1, 1);
    Query query;
    for (auto &head : query)
        for (auto &x : head)
            x = value(rng);
    std::vector<Match> expected;
    unsigned reads = 0, writes = 0;
    std::int64_t day = 1;
    constexpr auto extent = 32 * layers * (4096 + 256);
    WriteBudget budget(extent, {day, 0}, [&] { return day; });
    Pager pager(std::getenv("TMPDIR"), budget,
                [&](bool write, std::uint64_t offset, const void *ptr, std::size_t size) {
                    assert(!(offset % 4096 || size % 4096 ||
                             reinterpret_cast<std::uintptr_t>(ptr) % 4096));
                    assert(size == (write ? extent : 4096));
                    ++(write ? writes : reads);
                });
    Token t = sample(7);
    for (std::size_t b = 0; b < spill_threshold / 4; ++b) {
        t[2].pooled[0] = b < 64 ? 1 : 100;
        t[2].pooled[1] = 0.123f; // nonzero residual even on the cold pages
        auto &key = t[9].pooled;
        for (auto &x : key)
            x = value(rng);
        // Give the earliest cold block a winning non-representable key.
        if (!b)
            for (std::size_t i = 0; i < key.size(); ++i)
                key[i] = 16 * query[0][i];
        double score = 0;
        for (const auto &head : query) {
            double dot = 0;
            for (std::size_t i = 0; i < key.size(); ++i)
                dot += double(head[i]) * double(key[i]);
            score += std::max(dot, 0.);
        }
        expected.push_back({b, score});
        for (int n = 0; n < 4; ++n) {
            pager.append(t);
            assert(!pager.spill());
        }
    }
    assert(!writes && !budget.usage().bytes);
    {
        auto tx = pager.checkpoint();
        pager.append(t);
        assert(!pager.spill());
    }
    assert(!writes && pager.size() == spill_threshold);
    pager.append(t);
    assert(pager.spill() == extent && writes == 1);
    assert(!pager.spill());
    ++day;
    assert(pager.spill() == extent && writes == 2);
    Page page;
    BlockScales scales;
    for (auto b : {0, 31, 32, 63, 64, 8191}) {
        assert(pager.read(9, b, page, scales) == 4);
        for (int n = 0; n < 4; ++n) {
            assert(scales[n] == t[9].scales);
            for (int p = 0; p < 4; ++p)
                assert(page.planes[p][n] == t[9].planes[p]);
        }
    }
    assert(reads == 4);
    std::stable_sort(expected.begin(), expected.end(),
                     [](Match a, Match b) { return a.score > b.score; });
    auto result = pager.select(9, query);
    assert(reads > 4 && result.size() == 512);
    for (std::size_t i = 0; i < result.size(); ++i) {
        assert(result[i].block == expected[i].block);
        assert(result[i].score == expected[i].score);
    }
    auto before = reads;
    Query hot{};
    hot[0][0] = 1;
    auto hot_hits = pager.select(2, hot);
    assert(hot_hits.front().block == 64 && hot_hits.back().block == 575);
    assert(reads == before);
    auto ties = pager.select(0, {}, 3);
    assert(ties.size() == 3 && ties[2].block == 2 && reads == before);
}

static void index_budget() {
    constexpr std::size_t mib = 1024 * 1024;
    static_assert(Pager::index_capacity(mib) <= 410 * mib);
    WriteBudget budget;
    Pager pager(std::getenv("TMPDIR"), budget);
    Token t{};
    for (std::size_t i = 0; i < 128 * 1024; ++i) {
        pager.append(t);
        if ((i + 1) % 8192 == 0)
            pager.spill();
    }
    assert(pager.index_bytes() == 32768 * 10 * 130);
    assert(pager.index_bytes() <= 41 * mib);
    assert(pager.index_bytes() == Pager::index_capacity(pager.size()));
    std::cout << "index bytes at 128K / 1M: " << pager.index_bytes() << " / "
              << Pager::index_capacity(mib) << '\n';
}

int main() {
    rollback_parity();
    bounds();
    exact_after_spill();
    index_budget();
    std::cout << "pager: 4 passed\n";
}
