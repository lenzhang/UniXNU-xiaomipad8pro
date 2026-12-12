/* SPDX-License-Identifier: MIT */
#pragma once

#include <cstdint>
#include <cstring>
#include <span>
#include <stdexcept>
#include <vector>

namespace piano::a830::artifact {
constexpr size_t max_artifact_bytes = 16u << 20;


template<class T>
void append(std::vector<std::byte>& out, std::span<const T> values)
{
    if (values.size() > UINT32_MAX || values.size_bytes() > max_artifact_bytes - out.size() ||
        sizeof(uint32_t) > max_artifact_bytes - out.size() - values.size_bytes())
        throw std::length_error("shader cache artifact exceeds the resource limit");
    const auto count = uint32_t(values.size());
    const auto size = std::as_bytes(std::span(&count, 1));
    out.insert(out.end(), size.begin(), size.end());
    auto raw = std::as_bytes(values);
    out.insert(out.end(), raw.begin(), raw.end());
}

template<class T>
void append(std::vector<std::byte>& out, const T& value)
{
    append(out, std::span(&value, 1));
}

class Reader {
public:
    explicit Reader(std::span<const std::byte> disk) : remaining_(disk) {}

    template<class T>
    std::vector<T> read()
    {
        const auto bytes = bytes_for(sizeof(T));
        std::vector<T> result(bytes.size() / sizeof(T));
        if (!bytes.empty())
            std::memcpy(result.data(), bytes.data(), bytes.size());
        return result;
    }

    std::span<const std::byte> bytes_for(size_t stride)
    {
        if (remaining_.size() < sizeof(uint32_t))
            throw std::runtime_error("truncated shader cache field");
        uint32_t count;
        std::memcpy(&count, remaining_.data(), sizeof(count));
        remaining_ = remaining_.subspan(sizeof(count));
        if (count > remaining_.size() / stride)
            throw std::runtime_error("truncated shader cache payload");
        const auto bytes = remaining_.first(count * stride);
        remaining_ = remaining_.subspan(bytes.size());
        return bytes;
    }

    bool empty() const { return remaining_.empty(); }

private:
    std::span<const std::byte> remaining_;
};

} // namespace piano::a830::artifact
