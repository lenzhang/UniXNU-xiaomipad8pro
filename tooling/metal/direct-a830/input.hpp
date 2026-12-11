/* SPDX-License-Identifier: MIT */
#pragma once

#include "piano_a830_direct.hpp"

#include <filesystem>

namespace piano::a830 {

Pipeline compile_file(Engine& engine, const std::filesystem::path& path,
                      std::string_view entry, Size threads,
                      std::vector<uint32_t>* translated_spirv = nullptr);
std::filesystem::path executable_directory();

} // namespace piano::a830
