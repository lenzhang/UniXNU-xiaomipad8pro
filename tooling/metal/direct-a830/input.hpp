/* SPDX-License-Identifier: MIT */
#pragma once

#include "piano_a830_direct.hpp"

#include <filesystem>

namespace piano::a830 {

/* `full_threadgroups`: compile AIR as a dispatch of whole threadgroups does, on native subgroups. */
Pipeline compile_file(Engine& engine, const std::filesystem::path& path,
                      std::string_view entry, Size threads,
                      std::vector<uint32_t>* translated_spirv = nullptr,
                      bool full_threadgroups = false);
std::filesystem::path executable_directory();

} // namespace piano::a830
