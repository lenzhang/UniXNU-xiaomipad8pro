// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <array>
#include <cstdint>

namespace qwen4::kv {

using Half = _Float16;
using Key = std::array<Half, 128>;
using Query = std::array<std::array<float, 128>, 4>;

// A power-of-two step keeps the decoded products exact in binary64.
// The radius is rounded outward in units of step/256.
struct Summary {
    std::array<std::int8_t, 128> codes;
    std::int8_t exponent;
    std::uint8_t radius;
};
static_assert(sizeof(Summary) == 130);

Summary summarize(const Key &key);

class Scorer {
public:
    explicit Scorer(const Query &query);
    // Sum of four rectified dot products. Omit the common 1/sqrt(128).
    double exact(const Key &key) const;
    struct Bounds { double lower, upper; };
    Bounds bounds(const Summary &summary) const;

private:
    Query query_;
    double norm1_ = 0;
};

} // namespace qwen4::kv
