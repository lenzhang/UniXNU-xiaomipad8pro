/* SPDX-License-Identifier: MIT */
#pragma once

#include "input.hpp"

namespace piano::a830 {

void verify_air(Engine& engine, const std::filesystem::path& fixtures);
void benchmark_direct(Engine& engine, const std::filesystem::path& fixtures, unsigned iterations);

} // namespace piano::a830
