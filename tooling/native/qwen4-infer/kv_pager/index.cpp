// SPDX-License-Identifier: GPL-2.0-or-later
#include "index.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace qwen4::kv {

Summary summarize(const Key &key) {
    float peak = 0;
    for (float x : key) {
        if (!std::isfinite(x))
            throw std::domain_error("non-finite pooled key");
        peak = std::max(peak, std::abs(x));
    }
    if (!peak)
        return {};
    Summary s;
    int exponent = std::ilogb(peak) - 6;
    if (peak > std::ldexp(127.f, exponent))
        ++exponent;
    s.exponent = static_cast<std::int8_t>(exponent);
    float residual = 0;
    const float inv = std::ldexp(1.f, -exponent);
    for (std::size_t i = 0; i < key.size(); ++i) {
        const float scaled = key[i] * inv;
        const float code = std::round(scaled);
        s.codes[i] = static_cast<std::int8_t>(code);
        residual = std::max(residual, std::abs(scaled - code));
    }
    s.radius = static_cast<std::uint8_t>(std::ceil(residual * 256));
    return s;
}

Scorer::Scorer(const Query &query) : query_(query) {
    for (const auto &head : query)
        for (double x : head) {
            if (!std::isfinite(x))
                throw std::domain_error("non-finite QSA query");
            norm1_ += std::abs(x);
        }
}

template<class Values>
static double score(const Query &query, const Values &key) {
    double result = 0;
    for (const auto &head : query) {
        double dot = 0;
        for (std::size_t i = 0; i < head.size(); ++i)
            dot += static_cast<double>(head[i]) * static_cast<double>(key[i]);
        result += std::max(0., dot);
    }
    return result;
}

double Scorer::exact(const Key &key) const {
    return score(query_, key);
}

Scorer::Bounds Scorer::bounds(const Summary &s) const {
    const double approx = std::ldexp(score(query_, s.codes), s.exponent);
    if (!s.radius)
        return {approx, approx};
    // ReLU is 1-Lipschitz. Per-coordinate error <= radius/256 in
    // code units. Cover rounding of both dot sums and the L1 reduction:
    // 2 * 512 * 128 * 2^-52 < 3e-11 in the same units per unit L1.
    const double error = std::ldexp(norm1_ * (s.radius / 256. + 1e-10), s.exponent);
    return {std::max(0., approx - error), approx + error};
}

} // namespace qwen4::kv
