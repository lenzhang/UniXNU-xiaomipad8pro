// SPDX-License-Identifier: GPL-2.0-or-later
#include "head.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
#include <utility>

namespace qwen4::mtp {
namespace {

float dot(const Hidden &weights, const Hidden &h) {
    float sum = 0;
    for (std::size_t i = 0; i < width; ++i)
        sum += weights[i] * h[i];
    return sum;
}

bool better(Prediction a, Prediction b) {
    return a.logit > b.logit || (a.logit == b.logit && a.id < b.id);
}

class TopK {
public:
    explicit TopK(std::size_t count) : count_(count) { best_.reserve(count); }

    void offer(Prediction p) {
        if (best_.size() == count_) {
            if (!count_ || !better(p, best_.front()))
                return;
            std::pop_heap(best_.begin(), best_.end(), better);
            best_.pop_back();
        }
        best_.push_back(p);
        std::push_heap(best_.begin(), best_.end(), better);
    }

    std::vector<Prediction> finish() {
        std::sort_heap(best_.begin(), best_.end(), better);
        return std::move(best_);
    }

private:
    std::size_t count_;
    std::vector<Prediction> best_;
};

} // namespace

FullHead::FullHead(Reader read, Id vocab) : read_(std::move(read)), vocab_(vocab) {
    if (!vocab_ || !read_)
        throw std::invalid_argument("missing full output head");
}

void FullHead::row(Id id, Hidden &out) const {
    if (id >= vocab_)
        throw std::out_of_range("vocabulary ID");
    read_(id, out);
}

std::vector<Prediction> FullHead::verify(const std::vector<Hidden> &batch) const {
    if (batch.empty())
        return {};
    std::vector<Prediction> best(batch.size());
    Hidden weights;
    for (Id id = 0; id < vocab_; ++id) {
        row(id, weights);
        for (std::size_t j = 0; j < batch.size(); ++j) {
            Prediction p{id, dot(weights, batch[j])};
            if (!id || better(p, best[j]))
                best[j] = p;
        }
    }
    return best;
}

std::vector<Prediction> FullHead::top(const Hidden &h, std::size_t count) const {
    if (!count)
        return {};
    TopK best(std::min<std::size_t>(count, vocab_));
    Hidden weights;
    for (Id id = 0; id < vocab_; ++id) {
        row(id, weights);
        best.offer({id, dot(weights, h)});
    }
    return best.finish();
}

PackedRow PackedRow::pack(const Hidden &weights) {
    PackedRow packed;
    auto *out = packed.codes.data();
    for (std::size_t group = 0; group < packed.scales.size(); ++group) {
        const auto *w = weights.data() + group * 64;
        float peak = 0;
        for (int i = 0; i < 64; ++i) {
            if (!std::isfinite(w[i]))
                throw std::domain_error("non-finite draft weight");
            peak = std::max(peak, std::abs(w[i]));
        }
        const float scale = peak / 31;
        packed.scales[group] = scale;
        for (int i = 0; i < 64; i += 4) {
            unsigned bits = 0;
            for (int j = 0; j < 4; ++j) {
                int q = scale ? static_cast<int>(std::round(w[i + j] / scale)) : 0;
                bits |= static_cast<unsigned>(std::clamp(q, -31, 31) + 32) << (6 * j);
            }
            for (int b = 0; b < 3; ++b)
                *out++ = static_cast<std::uint8_t>(bits >> (8 * b));
        }
    }
    return packed;
}

float PackedRow::dot(const Hidden &h) const {
    const auto *in = codes.data();
    const auto *x = h.data();
    float sum = 0;
    for (float scale : scales) {
        float group = 0;
        for (int i = 0; i < 64; i += 4) {
            const int bits = in[0] | (in[1] << 8) | (in[2] << 16);
            in += 3;
            for (int j = 0; j < 4; ++j)
                group += *x++ * (((bits >> (6 * j)) & 63) - 32);
        }
        sum += group * scale;
    }
    return sum;
}

Shortlist::Shortlist(const FullHead &full, const std::vector<Id> &ranked, std::size_t limit)
    : full_(full), slots_(full.size(), std::numeric_limits<Id>::max()) {
    limit = std::min({limit, ranked.size(), std::size_t(full.size())});
    rows_.reserve(limit);
    ids_.reserve(limit);
    Hidden weights;
    for (Id id : ranked) {
        if (size() == limit)
            break;
        if (contains(id))
            continue;
        full.row(id, weights);
        slots_[id] = static_cast<Id>(size());
        ids_.push_back(id);
        rows_.push_back(PackedRow::pack(weights));
    }
}

bool Shortlist::contains(Id id) const {
    return id < slots_.size() && slots_[id] < rows_.size();
}

float Shortlist::logit(Id id, const Hidden &h) const {
    if (contains(id))
        return rows_[slots_[id]].dot(h);
    Hidden weights;
    full_.row(id, weights);
    return dot(weights, h);
}

std::vector<std::vector<Prediction>> Shortlist::draft_batch(
    const std::vector<Hidden> &batch, std::size_t count) const {
    std::vector<std::vector<Prediction>> result(batch.size());
    if (batch.empty() || !count)
        return result;
    if (count > size()) {
        for (std::size_t j = 0; j < batch.size(); ++j)
            result[j] = full_.top(batch[j], count);
        return result;
    }
    std::vector<TopK> heaps;
    for (std::size_t j = 0; j < batch.size(); ++j)
        heaps.emplace_back(count);
    for (std::size_t base = 0; base < size(); base += tile_rows) {
        const auto end = std::min(base + tile_rows, size());
        for (std::size_t j = 0; j < batch.size(); ++j)
            for (auto i = base; i < end; ++i)
                heaps[j].offer({ids_[i], rows_[i].dot(batch[j])});
    }
    for (std::size_t j = 0; j < batch.size(); ++j)
        result[j] = heaps[j].finish();
    return result;
}

std::vector<Prediction> Shortlist::draft(const Hidden &h, std::size_t count) const {
    auto batch = draft_batch({h}, count);
    return std::move(batch.front());
}

} // namespace qwen4::mtp
