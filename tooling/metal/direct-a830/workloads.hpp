/* SPDX-License-Identifier: MIT */
#pragma once

#include "piano_a830_direct.hpp"

namespace piano::a830 {

struct Workload {
    std::string_view entry;
    std::string_view library;
    Size threads;
    Size groups;
    unsigned output_slot;
    unsigned ulps;
    uint64_t work;
    std::vector<std::vector<float>> sources;
    std::vector<float> expected;
};

Workload add_workload();
Workload matrix_workload(bool reference);
Workload blur_workload();
Workload reduction_workload();
Workload triad_workload();
void verify_workload(const Workload& workload, std::span<const std::byte> output);

} // namespace piano::a830
