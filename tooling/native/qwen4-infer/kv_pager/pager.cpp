// SPDX-License-Identifier: GPL-2.0-or-later
#include "pager.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

namespace qwen4::kv {

namespace {
constexpr std::size_t keys_per_page = page_bytes / sizeof(Key);
struct alignas(page_bytes) KeyPage {
    Key keys[keys_per_page];
};
static_assert(keys_per_page == 16 && sizeof(KeyPage) == page_bytes);
} // namespace

struct Pager::Chunk {
    static constexpr std::size_t records = layers * chunk_blocks;
    struct Extent {
        Page pages[records];
        KeyPage originals[records / keys_per_page];
    };
    static_assert(sizeof(Extent) == records * (page_bytes + sizeof(Key)));
    std::unique_ptr<Extent> ram{new Extent};
    Summary index[records];
    BlockScales scales[records];
};

Pager::Pager(std::string directory, WriteBudget &budget, Arena::Observer trace)
    : arena_(std::move(directory), budget, std::move(trace)) {}

Pager::~Pager() = default;

std::size_t Pager::index_bytes() const {
    return chunks_.size() * sizeof(Chunk::index);
}

void Pager::append(const Token &token) {
    const auto chunk = size_ / chunk_tokens;
    const auto block = size_ / block_tokens % chunk_blocks;
    const auto slot = size_ % block_tokens;
    if (chunk == chunks_.size())
        chunks_.emplace_back(std::make_unique<Chunk>());
    auto &c = *chunks_[chunk];
    for (std::size_t l = 0; l < layers; ++l) {
        const auto i = l * chunk_blocks + block;
        const auto &t = token[l];
        for (std::size_t p = 0; p < t.planes.size(); ++p)
            c.ram->pages[i].planes[p][slot] = t.planes[p];
        c.scales[i][slot] = t.scales;
        if (slot + 1 == block_tokens) {
            c.index[i] = summarize(t.pooled);
            c.ram->originals[i / keys_per_page].keys[i % keys_per_page] = t.pooled;
        }
    }
    // Publish only once every layer is ready. A rejected fourth token
    // hides its whole summary until the replacement fourth token arrives.
    ++size_;
}

std::size_t Pager::spill() {
    if (active_ || size_ <= spill_threshold)
        return 0;
    auto start = arena_.size();
    const auto cold = (size_ - hot_tokens) / chunk_tokens;
    while (spilled_ < cold) {
        auto &ram = chunks_[spilled_]->ram;
        if (!arena_.append(ram.get(), sizeof(*ram)))
            break;
        ram.reset();
        ++spilled_;
    }
    return arena_.size() - start;
}

std::size_t Pager::read(std::size_t layer, std::size_t block, Page &out,
                        BlockScales &scales) const {
    if (layer >= layers || !size_ || block > (size_ - 1) / block_tokens)
        throw std::out_of_range("KV block");
    const auto chunk = block / chunk_blocks;
    const auto &c = *chunks_[chunk];
    const auto i = layer * chunk_blocks + block % chunk_blocks;
    const auto valid = std::min(block_tokens, size_ - block * block_tokens);
    if (!c.ram) {
        arena_.read(chunk * sizeof(Chunk::Extent) + i * page_bytes, &out, sizeof(out));
    } else {
        for (std::size_t p = 0; p < out.planes.size(); ++p) {
            auto &dest = out.planes[p];
            std::copy_n(c.ram->pages[i].planes[p].begin(), valid, dest.begin());
            std::fill(dest.begin() + valid, dest.end(), Plane{});
        }
    }
    std::copy_n(c.scales[i].begin(), valid, scales.begin());
    std::fill(scales.begin() + valid, scales.end(), Scales{});
    return valid;
}

std::vector<Match> Pager::select(std::size_t layer, const Query &query,
                                 std::size_t count) const {
    if (layer >= layers)
        throw std::out_of_range("QSA layer");
    const auto blocks = size_ / block_tokens;
    count = std::min(count, blocks);
    if (!count)
        return {};
    Scorer scorer(query);
    auto better = [](Match a, Match b) {
        return a.score > b.score || (a.score == b.score && a.block < b.block);
    };
    std::vector<Match> best;
    best.reserve(count);
    auto offer = [&](Match m) {
        if (best.size() == count) {
            if (!better(m, best.front()))
                return;
            std::pop_heap(best.begin(), best.end(), better);
            best.pop_back();
        }
        best.push_back(m);
        std::push_heap(best.begin(), best.end(), better);
    };

    // Compute the kth lower bound before touching flash. Even when the
    // winners are at the end, early cold blocks must clear that cutoff.
    std::vector<double> upper(blocks);
    bool refine = false;
    const auto start = layer * chunk_blocks;
    for (std::size_t b = 0; b < blocks; ++b) {
        const auto &chunk = *chunks_[b / chunk_blocks];
        auto range = scorer.bounds(chunk.index[start + b % chunk_blocks]);
        upper[b] = range.upper;
        refine |= range.lower != range.upper;
        offer({b, range.lower});
    }
    if (refine) {
        const Match cutoff = best.front();
        best.clear();
        KeyPage scratch;
        std::uint64_t cached = UINT64_MAX;
        for (std::size_t b = 0; b < blocks; ++b) {
            Match m{b, upper[b]};
            if (better(cutoff, m) || (best.size() == count && !better(m, best.front())))
                continue;
            const auto chunk = b / chunk_blocks;
            const auto &c = *chunks_[chunk];
            const auto i = start + b % chunk_blocks;
            if (c.index[i].radius) {
                const auto page = i / keys_per_page;
                const KeyPage *keys;
                if (c.ram) {
                    keys = &c.ram->originals[page];
                } else {
                    const auto offset = chunk * sizeof(Chunk::Extent) +
                        offsetof(Chunk::Extent, originals) + page * page_bytes;
                    if (offset != cached) {
                        arena_.read(offset, &scratch, sizeof(scratch));
                        cached = offset;
                    }
                    keys = &scratch;
                }
                m.score = scorer.exact(keys->keys[i % keys_per_page]);
            }
            offer(m);
        }
    }
    std::sort_heap(best.begin(), best.end(), better);
    return best;
}

Pager::Transaction::Transaction(Pager &pager) : pager_(&pager), base_(pager.size_) {
    if (pager.active_)
        throw std::logic_error("KV transaction already active");
    pager.active_ = true;
}

Pager::Transaction::~Transaction() {
    if (pager_) {
        pager_->size_ = base_;
        pager_->active_ = false;
    }
}

void Pager::Transaction::rollback(std::size_t keep) {
    if (!pager_ || keep > pager_->size_ - base_)
        throw std::out_of_range("KV rollback prefix");
    pager_->size_ = base_ + keep;
}

void Pager::Transaction::commit() {
    if (!pager_)
        throw std::logic_error("KV transaction closed");
    pager_->active_ = false;
    pager_ = nullptr;
}

} // namespace qwen4::kv
