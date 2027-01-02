// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. All rights reserved.
// 32.32 fixed point, rounded towards zero: what IOMFB::matrix_multiply uses for a display's colour matrix (ScalerStandIn.cpp).
#pragma once
#include <stdint.h>

struct Fx64_t {
    int64_t value;
    Fx64_t multiply(Fx64_t) const;
};

constexpr int64_t fx64Multiply(int64_t a, int64_t b) {return int64_t(__int128(a) * b / (__int128(1) << 32));}
