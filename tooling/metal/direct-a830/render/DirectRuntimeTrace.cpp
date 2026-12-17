/* SPDX-License-Identifier: MIT */
#include "DirectRuntimeTrace.hpp"
#include "DirectBuildTag.h"

#include <os/log.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

namespace piano::a830::render {
namespace {

constexpr uint64_t kRateNs = 1000000000ull; // at most one stat() per second
constexpr const char* kDefaultTrigger = "/var/tmp/piano-direct-trace";
constexpr const char* kDefaultOutput = "/var/tmp/piano-direct-trace.out";
constexpr size_t kTriggerReadLimit = 512;

uint64_t monotonic_ns_default()
{
    timespec time{};
    clock_gettime(CLOCK_MONOTONIC, &time);
    return uint64_t(time.tv_sec) * 1000000000ull + uint64_t(time.tv_nsec);
}

std::string trim(std::string_view text)
{
    size_t begin = 0, end = text.size();
    while (begin < end && (static_cast<unsigned char>(text[begin]) <= ' '))
        ++begin;
    while (end > begin && (static_cast<unsigned char>(text[end - 1]) <= ' '))
        --end;
    return std::string(text.substr(begin, end - begin));
}

// key=value lines; unknown keys and unparsable values fall back to defaults.
void parse_trigger(const std::string& path, int& frames, std::string& match, bool& descriptors)
{
    frames = 3;
    match.clear();
    descriptors = false;
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return;
    std::array<char, kTriggerReadLimit> bytes{};
    file.read(bytes.data(), bytes.size());
    std::string_view text(bytes.data(), size_t(file.gcount()));
    size_t at = 0;
    while (at < text.size())
    {
        const auto newline = text.find('\n', at);
        const auto line = trim(text.substr(at, newline == std::string_view::npos
                                                         ? text.size() - at
                                                         : newline - at));
        at = newline == std::string_view::npos ? text.size() : newline + 1;
        const auto equals = line.find('=');
        if (equals == std::string::npos)
            continue;
        const auto key = line.substr(0, equals);
        const auto value = line.substr(equals + 1);
        if (key == "frames")
        {
            try
            {
                const auto parsed = std::stoi(value);
                frames = std::clamp(parsed, 0, 1000);
            }
            catch (const std::exception&)
            {
                frames = 3;
            }
        }
        else if (key == "match")
        {
            match = value;
        }
        else if (key == "descriptors")
        {
            descriptors = value == "1";
        }
    }
}

} // namespace

RuntimeTrace::RuntimeTrace()
    : clock_(monotonic_ns_default), trigger_path_(kDefaultTrigger), output_path_(kDefaultOutput),
      log_(os_log_create("com.unixnu.piano.direct", "trace"))
{
}

void RuntimeTrace::set_trigger_path(std::string path)
{
    std::lock_guard lock(mutex_);
    trigger_path_ = std::move(path);
    state_ = State::idle;
    next_check_ns_ = 0;
}

void RuntimeTrace::set_output_path(std::string path)
{
    std::lock_guard lock(mutex_);
    output_path_ = std::move(path);
}

void RuntimeTrace::set_clock(std::function<uint64_t()> clock)
{
    std::lock_guard lock(mutex_);
    clock_ = std::move(clock);
    next_check_ns_ = 0;
}

bool RuntimeTrace::check()
{
    std::lock_guard lock(mutex_);
    const auto now = clock_();
    if (now < next_check_ns_)
        return false; // absent file = zero work beyond the rate-limited stat
    next_check_ns_ = now + kRateNs;
    struct stat info{};
    const bool present = stat(trigger_path_.c_str(), &info) == 0 && S_ISREG(info.st_mode);
    if (!present)
    {
        // A running capture keeps its quota: deleting the trigger while the
        // capture is active never cancels it.
        if (state_ == State::done)
            state_ = State::idle;
        return false;
    }
    if (state_ == State::active)
    {
        // Remember the newest mtime so a touch during the capture re-arms
        // immediately after the capture ends.
        mtime_sec_ = info.st_mtimespec.tv_sec;
        mtime_nsec_ = info.st_mtimespec.tv_nsec;
        return false;
    }
    if (state_ == State::done && info.st_mtimespec.tv_sec == mtime_sec_ && info.st_mtimespec.tv_nsec == mtime_nsec_)
        return false; // one touch = one capture, re-arm only on mtime change
    return arm_locked();
}

bool RuntimeTrace::arm_locked()
{
    int frames = 3;
    std::string pattern;
    parse_trigger(trigger_path_, frames, pattern, descriptors_);
    state_ = State::active;
    frames_left_ = frames;
    match_ = std::move(pattern);
    pass_seq_ = 0;
    ++captures_;
    mtime_sec_ = 0;
    mtime_nsec_ = 0;
    struct stat info{};
    if (stat(trigger_path_.c_str(), &info) == 0)
    {
        mtime_sec_ = info.st_mtimespec.tv_sec;
        mtime_nsec_ = info.st_mtimespec.tv_nsec;
    }
    open_failed_ = false;
    output_ = std::fopen(output_path_.c_str(), "a"); // O_APPEND semantics
    if (output_)
        std::setvbuf(static_cast<FILE*>(output_), nullptr, _IOLBF, 4096);
    else
        open_failed_ = true;
    std::string header = "capture pid=" + std::to_string(getpid()) + " name=" +
                         (getprogname() ? getprogname() : "?") + " build=render:" PIANO_DIRECT_BUILD_TAG +
                         " out=" + output_path_ + " frames=" + std::to_string(frames_left_) +
                         " match=" + match_ + (descriptors_ ? " descriptors=1" : "");
    if (open_failed_)
        header += " open-failed=errno=" + std::to_string(errno) + " os-log-fallback";
    emit_locked(header);
    if (frames_left_ == 0)
        close_locked(); // frames=0 traces nothing
    return true;
}

void RuntimeTrace::frame()
{
    std::lock_guard lock(mutex_);
    if (state_ != State::active || frames_left_ <= 0)
        return;
    if (--frames_left_ == 0)
        close_locked();
}

bool RuntimeTrace::capturing() const
{
    std::lock_guard lock(mutex_);
    return state_ == State::active && frames_left_ > 0;
}

bool RuntimeTrace::matches(std::string_view vertex_name, std::string_view fragment_name) const
{
    std::lock_guard lock(mutex_);
    if (state_ != State::active || frames_left_ <= 0 || match_.empty())
        return false;
    return vertex_name.find(match_) != std::string_view::npos ||
           fragment_name.find(match_) != std::string_view::npos;
}

bool RuntimeTrace::descriptors() const
{
    std::lock_guard lock(mutex_);
    return state_ == State::active && descriptors_;
}

void RuntimeTrace::close_locked()
{
    emit_locked("capture-end captures=" + std::to_string(captures_));
    if (output_)
    {
        std::fclose(static_cast<FILE*>(output_));
        output_ = nullptr;
    }
    state_ = State::done;
}

void RuntimeTrace::emit(std::string_view line)
{
    std::lock_guard lock(mutex_);
    emit_locked(line);
}

uint64_t RuntimeTrace::next_pass_id()
{
    std::lock_guard lock(mutex_);
    return ++pass_seq_;
}

void RuntimeTrace::emit_locked(std::string_view line)
{
    if (output_)
    {
        std::fwrite(line.data(), 1, line.size(), static_cast<FILE*>(output_));
        std::fputc('\n', static_cast<FILE*>(output_));
        std::fflush(static_cast<FILE*>(output_));
        ++file_lines_;
        return;
    }
    if (auto log = static_cast<os_log_t>(log_))
    {
        const std::string terminated(line);
        os_log(log, "%{public}s", terminated.c_str());
        ++os_log_lines_;
        last_log_line_ = terminated;
    }
}

void RuntimeTrace::append_hex(std::string& line, std::span<const std::byte> bytes, size_t limit)
{
    char word[4];
    for (size_t i = 0; i < bytes.size() && i < limit; ++i)
    {
        std::snprintf(word, sizeof(word), " %02x", std::to_integer<int>(bytes[i]));
        line += word;
    }
    if (bytes.size() > limit)
        line += " ...";
}

uint64_t RuntimeTrace::captures() const
{
    std::lock_guard lock(mutex_);
    return captures_;
}

uint64_t RuntimeTrace::file_lines() const
{
    std::lock_guard lock(mutex_);
    return file_lines_;
}

uint64_t RuntimeTrace::os_log_lines() const
{
    std::lock_guard lock(mutex_);
    return os_log_lines_;
}

bool RuntimeTrace::output_open_failed() const
{
    std::lock_guard lock(mutex_);
    return open_failed_;
}

std::string RuntimeTrace::last_log_line() const
{
    std::lock_guard lock(mutex_);
    return last_log_line_;
}

} // namespace piano::a830::render
