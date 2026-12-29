// SPDX-License-Identifier: GPL-2.0-or-later
#include "tree.hpp"

#include <cassert>
#include <iostream>
#include <stdexcept>

using namespace qwen4;
using namespace qwen4::mtp;

namespace {

struct Fixture {
    kv::WriteBudget budget;
    kv::Pager pager{".", budget};
    unsigned reads = 0, forwards = 0;
    bool fail = false;
    FullHead full{[this](Id id, Hidden &row) {
        if (fail && id == 8)
            throw std::runtime_error("synthetic head failure");
        ++reads;
        row = {};
        row[id] = 1;
    }, 10};
    Shortlist list{full, {1, 2, 3, 4, 5, 6, 7, 8}};

    static kv::Token token(Id id) {
        kv::Token t{};
        for (auto &l : t) {
            l.pooled[0] = id;
            l.scales[1] = id;
            l.planes[0].fill(static_cast<std::int8_t>(id));
        }
        return t;
    }

    static Hidden draft(const Tree &tree, std::size_t i) {
        Hidden h{};
        auto id = tree[i].token;
        if (id < 4) {
            h[2 * id + 1] = 2;
            h[2 * id + 2] = 1;
        } else {
            h[7] = 1;
        }
        return h;
    }

    Forward forward(std::vector<Id> targets) {
        return [this, targets](const kv::Pager &prefix, const Tree &tree,
                               std::vector<Hidden> &hidden, std::vector<kv::Token> &kv) {
            ++forwards;
            assert(tree.size() == targets.size());
            for (std::size_t i = 0; i < tree.size(); ++i) {
                std::uint64_t mask = 1;
                auto pos = prefix.size();
                for (auto j = i; j; j = tree[j].parent) {
                    assert(tree[j].parent < j);
                    mask |= std::uint64_t{1} << j;
                    ++pos;
                }
                assert(tree[i].mask == mask && tree[i].position == pos);
                hidden[i][targets[i]] = 1;
                kv[i] = token(tree[i].token);
            }
        };
    }
};

void branch_switch() {
    Fixture f;
    f.pager.append(f.token(8));
    f.pager.append(f.token(8));
    auto before = f.reads;
    auto step = run(f.pager, f.list, 0, {2, 2, 1, 1, 1}, f.draft,
                    f.forward({2, 3, 5, 6, 7, 9, 0, 0}));
    assert(f.forwards == 1 && f.reads - before == f.full.size());
    assert((step.path == std::vector<std::size_t>{0, 2, 5}));
    assert(step.accepted() == 2 && step.rejected() == 5);
    assert(step.next == 9 && !f.list.contains(step.next));

    kv::Pager direct(".", f.budget);
    for (auto id : {8, 8, 0, 2, 5})
        direct.append(f.token(id));
    assert(f.pager.size() == direct.size());
    for (std::size_t l = 0; l < kv::layers; ++l) {
        kv::Query q{};
        q[0][0] = 1;
        assert(f.pager.select(l, q).front().score == 2);
        for (int b = 0; b < 2; ++b) {
            kv::Page a, d;
            kv::BlockScales sa, sd;
            assert(f.pager.read(l, b, a, sa) == direct.read(l, b, d, sd));
            assert(a.planes == d.planes && sa == sd);
        }
    }
}

void reject_and_resume() {
    Fixture f;
    auto miss = run(f.pager, f.list, 0, {2, 2, 1}, f.draft,
                    f.forward({9, 0, 0, 0, 0, 0}));
    assert(miss.accepted() == 0 && miss.rejected() == 5 && miss.next == 9);
    assert(f.pager.size() == 1);
    auto bonus = run(f.pager, f.list, miss.next, {}, {}, f.forward({4}));
    assert(bonus.path.size() == 1 && bonus.next == 4 && f.pager.size() == 2);
    kv::Page page;
    kv::BlockScales scales;
    assert(f.pager.read(0, 0, page, scales) == 2);
    assert(page.planes[0][1][0] == 9);
}

void linear_acceptance() {
    Fixture f;
    for (unsigned width = 6; width <= 8; ++width) {
        const auto before = f.reads;
        const auto size = f.pager.size();
        auto next = [](Id id) { return id % 8 + 1; };
        auto draft = [next](const Tree &tree, std::size_t i) {
            Hidden h{};
            h[next(tree[i].token)] = 1;
            return h;
        };
        std::vector<Id> targets;
        for (Id id = 1; id <= width; ++id)
            targets.push_back(next(id));
        auto step = run(f.pager, f.list, 1, std::vector<std::size_t>(width - 1, 1),
                        draft, f.forward(targets));
        assert(step.accepted() == width - 1 && !step.rejected());
        assert(step.next == next(width) && f.pager.size() == size + width);
        assert(f.reads - before == f.full.size());
    }
    assert(f.forwards == 3);
}

void greedy_parity() {
    Fixture f;
    kv::Pager direct(".", f.budget);
    // Vary the target by absolute position so the same draft can lead
    // to primary acceptance, sibling acceptance or an off-list correction.
    auto target = [](Id id, std::size_t pos) -> Id {
        return (id * 3 + pos * 7 + 1) % 10;
    };
    Forward forward = [&](const kv::Pager &, const Tree &tree,
                          std::vector<Hidden> &hidden, std::vector<kv::Token> &kv) {
        for (std::size_t i = 0; i < tree.size(); ++i) {
            auto id = tree[i].token;
            hidden[i][target(id, tree[i].position)] = 1;
            kv[i] = f.token(id);
        }
    };
    Id seed = 0;
    std::size_t accepted = 0;
    while (direct.size() < 1024) {
        auto step = run(f.pager, f.list, seed, {2, 2, 1, 1, 1}, f.draft, forward);
        accepted += step.accepted();
        for (auto node : step.path) {
            assert(step.tree[node].token == seed);
            direct.append(f.token(seed));
            seed = target(seed, direct.size() - 1);
        }
        assert(step.next == seed && direct.size() == f.pager.size());
    }
    assert(accepted > 0);
    for (std::size_t b = 0; b * 4 < direct.size(); ++b) {
        kv::Page a, d;
        kv::BlockScales sa, sd;
        assert(f.pager.read(0, b, a, sa) == direct.read(0, b, d, sd));
        assert(a.planes == d.planes && sa == sd);
    }
}

void exception_rollback() {
    Fixture f;
    for (int i = 0; i < 3; ++i)
        f.pager.append(f.token(8));
    f.fail = true;
    try {
        run(f.pager, f.list, 0, {2, 2, 1}, f.draft, f.forward({1, 3, 5, 0, 0, 0}));
        assert(false);
    } catch (const std::runtime_error &) {}
    assert(f.pager.size() == 3 && f.pager.select(0, {}).empty());
    f.fail = false;
    auto step = run(f.pager, f.list, 4, {}, {}, f.forward({7}));
    assert(step.next == 7 && f.pager.size() == 4);
    try {
        run(f.pager, f.list, 0, std::vector<std::size_t>(64, 1), f.draft, {});
        assert(false);
    } catch (const std::length_error &) {}
    assert(f.pager.size() == 4);
}

} // namespace

int main() {
    branch_switch();
    reject_and_resume();
    linear_acceptance();
    exception_rollback();
    greedy_parity();
    std::cout << "tree: 5 passed\n";
}
