// SPDX-License-Identifier: GPL-2.0-or-later
#include "tree.hpp"

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace qwen4::mtp {
namespace {

Tree propose(std::size_t position, const Shortlist &head, Id seed,
             const std::vector<std::size_t> &fanout, const Draft &draft) {
    if (seed >= head.full().size())
        throw std::out_of_range("seed outside vocabulary");
    Tree tree{{seed, 0, position, 1}};
    constexpr auto mask_bits = std::numeric_limits<std::uint64_t>::digits;
    for (std::size_t first = 0; first < tree.size() && first < fanout.size();) {
        const auto end = tree.size();
        std::vector<Hidden> states;
        std::vector<std::size_t> parents;
        std::size_t count = 0, remaining = mask_bits - end;
        for (auto i = first; i < std::min(end, fanout.size()); ++i) {
            if (!fanout[i])
                continue;
            const auto n = std::min<std::size_t>(fanout[i], head.full().size());
            if (n > remaining)
                throw std::length_error("tree exceeds attention mask width");
            remaining -= n;
            count = std::max(count, n);
            parents.push_back(i);
            states.push_back(draft(tree, i));
        }
        const auto choices = head.draft_batch(states, count);
        for (std::size_t j = 0; j < parents.size(); ++j) {
            const auto parent = parents[j];
            const auto n = std::min(fanout[parent], choices[j].size());
            for (std::size_t k = 0; k < n; ++k) {
                auto mask = tree[parent].mask | (std::uint64_t{1} << tree.size());
                tree.push_back({choices[j][k].id, parent, tree[parent].position + 1, mask});
            }
        }
        first = end;
    }
    return tree;
}

} // namespace

Step run(kv::Pager &pager, const Shortlist &head, Id seed,
         const std::vector<std::size_t> &fanout, const Draft &draft,
         const Forward &forward) {
    Step step{propose(pager.size(), head, seed, fanout, draft), {}, 0};
    const auto &tree = step.tree;
    std::vector<Hidden> hidden(tree.size());
    std::vector<kv::Token> tokens(tree.size());
    forward(pager, tree, hidden, tokens);
    if (hidden.size() < tree.size() || tokens.size() < tree.size())
        throw std::length_error("missing tree output");

    // Optimistically stage the highest-ranked chain. Sibling KV and
    // recurrent state stay in node-local scratch, never in its attention path.
    auto tx = pager.checkpoint();
    std::size_t primary = 0;
    pager.append(tokens[0]);
    for (std::size_t i = 1; i < tree.size(); ++i) {
        if (tree[i].parent == primary) {
            pager.append(tokens[i]);
            primary = i;
        }
    }

    const auto exact = head.full().verify(hidden);
    step.path.push_back(0);
    // Parents precede children. Once a match is taken, siblings are skipped.
    for (std::size_t i = 1; i < tree.size(); ++i) {
        const auto parent = step.path.back();
        if (tree[i].parent == parent && tree[i].token == exact[parent].id)
            step.path.push_back(i);
    }
    step.next = exact[step.path.back()].id;
    std::size_t common = 0;
    while (common < step.path.size() &&
           (tree[primary].mask & (std::uint64_t{1} << step.path[common])))
        ++common;
    tx.rollback(common);
    for (auto i = common; i < step.path.size(); ++i)
        pager.append(tokens[step.path[i]]);
    tx.commit();
    return step;
}

} // namespace qwen4::mtp
