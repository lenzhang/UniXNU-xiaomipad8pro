/* SPDX-License-Identifier: MIT */
#pragma once

#include <array>
#include <cstdint>

namespace piano::a830::rt::texture_fixture {

inline constexpr std::array<uint32_t, 3> grid{19, 11, 1};
inline constexpr std::array<uint32_t, 3> local{8, 4, 1};
inline constexpr std::array<float, 4> camera{-0.015625f, -0.015625f, 2.0f, 0.0625f};
inline constexpr float instance_x = 0.25f;

} // namespace piano::a830::rt::texture_fixture
