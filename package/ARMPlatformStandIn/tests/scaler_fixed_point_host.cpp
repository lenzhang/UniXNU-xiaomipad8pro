// SPDX-License-Identifier: GPL-2.0-or-later
// Fx64_t::multiply as the collection's own function computes it: on the magnitudes, half by half, and the sign afterwards.
// c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined scaler_fixed_point_host.cpp -o /tmp/scaler_fixed_point && /tmp/scaler_fixed_point
#include "../ScalerFixedPoint.h"
#include <cstdio>

static int64_t byHalves(int64_t a, int64_t b)
{
    const uint64_t x = a < 0 ? 0 - uint64_t(a) : uint64_t(a), y = b < 0 ? 0 - uint64_t(b) : uint64_t(b);
    const uint64_t xl = uint32_t(x), xh = x >> 32, yl = uint32_t(y), yh = y >> 32;
    const uint64_t sum = ((xh * yh) << 32) + xh * yl + xl * yh + ((xl * yl) >> 32);
    return int64_t((a ^ b) < 0 ? 0 - sum : sum);
}

int main()
{
    constexpr int64_t one = int64_t(1) << 32;
    const int64_t values[] = {0, 1, -1, one, -one, one / 2, -one / 2, one + 1, -one - 1, one / 3, -one / 3, 7 * one + 12345, -7 * one - 12345,
                              1000 * one + 999, -1000 * one - 999};
    int bad = 0;
    for (const int64_t a : values)
        for (const int64_t b : values)
            bad += fx64Multiply(a, b) != byHalves(a, b);
    bad += fx64Multiply(-1, one / 2) != 0;   // towards zero, not down
    uint64_t seed = 1;
    for (int i = 0; i < 100000; ++i) {
        seed = seed * 6364136223846793005u + 1442695040888963407u;
        const int64_t a = int64_t(seed) >> 20;
        seed = seed * 6364136223846793005u + 1442695040888963407u;
        const int64_t b = int64_t(seed) >> 28;
        bad += fx64Multiply(a, b) != byHalves(a, b);
    }
    std::puts(bad ? "FAIL: 32.32 multiplication" : "PASS: 32.32 multiplication, rounded towards zero");
    return bad != 0;
}
