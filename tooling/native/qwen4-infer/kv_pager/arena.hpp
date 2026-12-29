// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

namespace qwen4::kv {

constexpr std::size_t page_bytes = 4096;

// Share one counter across sessions on the inference thread. The host can
// persist usage() with its own settings and restore it on process restart.
class WriteBudget {
public:
    struct Usage {
        std::int64_t utc_day;
        std::uint64_t bytes;
    };
    using Clock = std::function<std::int64_t()>;
    explicit WriteBudget(std::uint64_t limit = 20'000'000'000ULL,
                         Usage previous = {0, 0}, Clock clock = {});
    bool reserve(std::uint64_t bytes);
    Usage usage() const { return used_; }

private:
    std::uint64_t limit_;
    Usage used_;
    Clock clock_;
};

// Private, ephemeral, append-only. No file creation until the first spill.
class Arena {
public:
    using Observer = std::function<void(bool write, std::uint64_t offset,
                                        const void *buffer, std::size_t bytes)>;
    Arena(std::string directory, WriteBudget &budget, Observer trace = {});
    ~Arena();
    Arena(const Arena &) = delete;
    Arena &operator=(const Arena &) = delete;

    bool append(const void *buffer, std::size_t bytes);
    void read(std::uint64_t offset, void *buffer, std::size_t bytes) const;
    std::uint64_t size() const { return end_; }

private:
    void open_file();
    std::string directory_;
    WriteBudget &budget_;
    Observer trace_;
    int fd_ = -1;
    std::uint64_t end_ = 0;
};

} // namespace qwen4::kv
