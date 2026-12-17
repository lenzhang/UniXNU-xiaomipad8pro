/* SPDX-License-Identifier: MIT */
#pragma once

#include <algorithm>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace piano::a830::render {

// Lossless, bounded-line hex dump for `programs=1` captures. Unlike the
// ordinary upload trace's 1 KiB prefix limit, this emits every byte in 96-byte
// rows (stopping immediately if `emit` signals the capture byte cap was hit).
template<class Emit>
void trace_bytes(std::string_view prefix, std::span<const std::byte> bytes, Emit emit)
{
    constexpr char hex[] = "0123456789abcdef";
    constexpr size_t row_bytes = 96;
    for (size_t at = 0; at < bytes.size(); at += row_bytes) {
        std::string line(prefix);
        line += " offset=" + std::to_string(at) + " hex=";
        for (auto byte : bytes.subspan(at, std::min(row_bytes, bytes.size() - at))) {
            const auto b = std::to_integer<unsigned>(byte);
            line += hex[b >> 4];
            line += hex[b & 15];
        }
        if constexpr (std::is_convertible_v<decltype(emit(line)), bool>) {
            if (!emit(line))
                break;
        } else {
            emit(line);
        }
    }
}

} // namespace piano::a830::render
