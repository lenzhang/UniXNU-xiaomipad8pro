// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddmr6 and contributors
// Origin: yzddmr6/onepluspad-2pro-macos@8ba1bacd308cd8c9f370867ffa0f331450a854c4 tests/metal/conformance/Gpu.{h,mm}
#pragma once
#include <array>
#include <cmath>

using Color = std::array<float, 4>;

inline bool near(Color a, Color b, float tolerance) {
    for (int i = 0; i < 4; i++)
        if (!(std::abs(a[i] - b[i]) <= tolerance) && !(a[i] == b[i]) && !(std::isnan(a[i]) && std::isnan(b[i]))) return false;
    return true;
}
