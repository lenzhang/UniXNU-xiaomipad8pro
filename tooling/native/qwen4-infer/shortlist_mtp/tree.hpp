// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "head.hpp"
#include "../kv_pager/pager.hpp"

namespace qwen4::mtp {

struct Node {
    Id token;
    std::size_t parent; // root is its own parent
    std::size_t position;
    std::uint64_t mask; // ancestors + self. All committed prefix KV is also visible.
};
using Tree = std::vector<Node>;

// Supply a draft hidden state at a parent, then one masked model forward
// over the entire tree. Output j contains state AFTER consuming node j,
// including its path-specific pooled key if it closes a four-token block.
using Draft = std::function<Hidden(const Tree &, std::size_t parent)>;
using Forward = std::function<void(const kv::Pager &, const Tree &,
                                   std::vector<Hidden> &, std::vector<kv::Token> &)>;

struct Step {
    Tree tree;
    std::vector<std::size_t> path; // committed node indices including seed
    Id next; // exact correction or bonus, pending as the next seed
    std::size_t accepted() const { return path.size() - 1; }
    std::size_t rejected() const { return tree.size() - path.size(); }
};

// fanout[i] requests that many children of breadth-first node i.
// {2,2,1,1,1} gives eight inputs including the known seed.
Step run(kv::Pager &pager, const Shortlist &head, Id seed,
         const std::vector<std::size_t> &fanout, const Draft &draft,
         const Forward &forward);

} // namespace qwen4::mtp
