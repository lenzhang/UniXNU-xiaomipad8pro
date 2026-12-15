/* SPDX-License-Identifier: MIT */
#pragma once
#include "piano_a830_direct.hpp"
#include "compiler.h"
#include <stdexcept>
#include <string>
#include <vector>

namespace piano::a830 {

inline std::vector<piano_direct_function_constant> air_constants(std::span<const FunctionConstant> constants)
{
    std::vector<piano_direct_function_constant> values;
    values.reserve(constants.size());
    for (const auto& constant : constants) {
        if (constant.bytes.empty())
            throw std::invalid_argument("Metal function constant has no value");
        values.push_back({constant.index, constant.metal_data_type,
                          reinterpret_cast<const uint8_t*>(constant.bytes.data()), constant.bytes.size(),
                          constant.name.data(), constant.name.size()});
    }
    return values;
}

struct AirInput {
    struct LinkStorage {
        std::string entry;
        std::string specialized_name;
        std::vector<piano_direct_function_constant> constants;
    };

    AirInput(std::span<const std::byte> air, std::string_view entry,
             std::span<const FunctionConstant> constants, std::span<const LinkedAirFunction> linked)
        : name(entry), values(air_constants(constants))
    {
        if (air.empty() || entry.empty() || entry.find('\0') != std::string_view::npos)
            throw std::invalid_argument("AIR input and entry point are required");
        storage.reserve(linked.size());
        links.reserve(linked.size());
        for (const auto& function : linked) {
            if (function.air.empty() || function.entry.empty() || function.entry.find('\0') != std::string_view::npos ||
                function.specialized_name.find('\0') != std::string_view::npos)
                throw std::invalid_argument("invalid linked Metal function");
            const auto& owner = storage.emplace_back(LinkStorage{
                std::string(function.entry), std::string(function.specialized_name), air_constants(function.constants)});
            links.push_back({reinterpret_cast<const uint8_t*>(function.air.data()), function.air.size(), owner.entry.c_str(),
                             owner.specialized_name.empty() ? nullptr : owner.specialized_name.c_str(),
                             owner.constants.data(), owner.constants.size(), uint32_t(function.visibility)});
        }
    }

    std::string name;
    std::vector<piano_direct_function_constant> values;
    std::vector<LinkStorage> storage;
    std::vector<piano_direct_linked_function> links;
};

} // namespace piano::a830
