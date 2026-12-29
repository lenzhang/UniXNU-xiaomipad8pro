// SPDX-License-Identifier: GPL-2.0-or-later
#include "arena.hpp"

#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <fcntl.h>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace qwen4::kv {

WriteBudget::WriteBudget(std::uint64_t limit, Usage previous, Clock clock)
    : limit_(limit), used_(previous), clock_(std::move(clock)) {}

bool WriteBudget::reserve(std::uint64_t bytes) {
    const auto day = clock_ ? clock_() : std::time(nullptr) / 86400;
    if (day > used_.utc_day)
        used_ = {day, 0};
    if (used_.bytes > limit_ || bytes > limit_ - used_.bytes)
        return false;
    used_.bytes += bytes;
    return true;
}

Arena::Arena(std::string directory, WriteBudget &budget, Observer trace)
    : directory_(std::move(directory)), budget_(budget), trace_(std::move(trace)) {}

Arena::~Arena() {
    if (fd_ >= 0)
        ::close(fd_);
}

void Arena::open_file() {
    auto path = directory_ + "/qwen4-kv-XXXXXX";
    int fd = ::mkstemp(path.data());
    if (fd < 0)
        throw std::system_error(errno, std::generic_category(), "mkstemp");
    if (::unlink(path.c_str()) < 0 ||
        ::fcntl(fd, F_SETFD, FD_CLOEXEC) < 0
#ifdef F_NOCACHE
        || ::fcntl(fd, F_NOCACHE, 1) < 0
#endif
    ) {
        const int error = errno;
        ::close(fd);
        throw std::system_error(error, std::generic_category(), "configure KV arena");
    }
    fd_ = fd;
}

static void check_io(std::uint64_t offset, const void *buffer, std::size_t bytes) {
    constexpr auto max = std::numeric_limits<off_t>::max();
    if (!buffer || !bytes || offset % page_bytes || bytes % page_bytes ||
        reinterpret_cast<std::uintptr_t>(buffer) % page_bytes ||
        bytes > static_cast<std::uint64_t>(max) || offset > max - bytes)
        throw std::invalid_argument("unaligned or oversized KV I/O");
}

bool Arena::append(const void *buffer, std::size_t bytes) {
    check_io(end_, buffer, bytes);
    // Charge attempted bytes conservatively, even on short writes. A partial
    // extent is never published. Never retry an unaligned suffix.
    if (!budget_.reserve(bytes))
        return false;
    if (fd_ < 0)
        open_file();
    ssize_t n;
    do {
        if (trace_)
            trace_(true, end_, buffer, bytes);
        n = ::pwrite(fd_, buffer, bytes, static_cast<off_t>(end_));
    } while (n < 0 && errno == EINTR);
    if (n != static_cast<ssize_t>(bytes))
        throw std::system_error(n < 0 ? errno : EIO, std::generic_category(), "KV pwrite");
    end_ += bytes;
    return true;
}

void Arena::read(std::uint64_t offset, void *buffer, std::size_t bytes) const {
    check_io(offset, buffer, bytes);
    if (offset > end_ || bytes > end_ - offset)
        throw std::out_of_range("unpublished KV extent");
    ssize_t n;
    do {
        if (trace_)
            trace_(false, offset, buffer, bytes);
        n = ::pread(fd_, buffer, bytes, static_cast<off_t>(offset));
    } while (n < 0 && errno == EINTR);
    if (n != static_cast<ssize_t>(bytes))
        throw std::system_error(n < 0 ? errno : EIO, std::generic_category(), "KV pread");
}

} // namespace qwen4::kv
