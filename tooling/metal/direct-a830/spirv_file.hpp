/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <vector>

namespace piano::a830 {

inline std::vector<uint32_t> read_spirv(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input)
        throw std::runtime_error("cannot open SPIR-V file " + path.string());
    const std::streamoff bytes = input.tellg();
    if (bytes < 20 || bytes % sizeof(uint32_t) != 0)
        throw std::runtime_error("SPIR-V file has an invalid size " + path.string());

    std::vector<uint32_t> words(size_t(bytes) / sizeof(uint32_t));
    input.seekg(0);
    if (!input.read(reinterpret_cast<char*>(words.data()), bytes))
        throw std::runtime_error("cannot read SPIR-V file " + path.string());
    return words;
}

} // namespace piano::a830
