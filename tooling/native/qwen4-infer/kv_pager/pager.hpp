// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "arena.hpp"
#include "index.hpp"

#include <memory>
#include <vector>

namespace qwen4::kv {

constexpr std::size_t layers = 10;
constexpr std::size_t block_tokens = 4;
constexpr std::size_t spill_threshold = 32 * 1024;
constexpr std::size_t hot_tokens = 2048;

using Plane = std::array<std::int8_t, 256>;
using Scales = std::array<Half, 4>;
struct LayerToken {
    // K0, K1, V0, V1, each with its own FP16 scale.
    std::array<Plane, 4> planes;
    Scales scales;
    Key pooled; // supplied by the model on the fourth token only
};
using Token = std::array<LayerToken, layers>;
struct alignas(page_bytes) Page {
    std::array<std::array<Plane, block_tokens>, 4> planes;
};
static_assert(sizeof(Page) == page_bytes);
using BlockScales = std::array<Scales, block_tokens>;
static_assert(sizeof(BlockScales) == 32);

struct Match {
    std::size_t block;
    double score;
};

// One writer. Explicit spill() between bursts keeps writes off the decode path.
class Pager {
public:
    explicit Pager(std::string directory, WriteBudget &budget, Arena::Observer trace = {});
    ~Pager();
    std::size_t size() const { return size_; }
    void append(const Token &token);
    std::size_t spill(); // returns bytes newly spilled, zero if blocked or hot
    std::uint64_t flash_bytes() const { return arena_.size(); }
    std::size_t index_bytes() const;
    static constexpr std::size_t index_capacity(std::size_t tokens) {
        return (tokens / chunk_tokens + (tokens % chunk_tokens != 0)) *
               chunk_blocks * layers * sizeof(Summary);
    }
    // Return the valid token count, zeroing any unused suffix.
    std::size_t read(std::size_t layer, std::size_t block, Page &out,
                     BlockScales &scales) const;
    std::vector<Match> select(std::size_t layer, const Query &query,
                              std::size_t count = 512) const;

    class Transaction {
    public:
        Transaction(const Transaction &) = delete;
        Transaction &operator=(const Transaction &) = delete;
        ~Transaction();
        void rollback(std::size_t keep = 0);
        void commit();
    private:
        friend class Pager;
        explicit Transaction(Pager &pager);
        Pager *pager_;
        std::size_t base_;
    };
    Transaction checkpoint() { return Transaction(*this); }

private:
    static constexpr std::size_t chunk_blocks = 32;
    static constexpr std::size_t chunk_tokens = chunk_blocks * block_tokens;
    struct Chunk;
    Arena arena_;
    std::vector<std::unique_ptr<Chunk>> chunks_;
    std::size_t size_ = 0;
    std::size_t spilled_ = 0;
    bool active_ = false;
};

} // namespace qwen4::kv
