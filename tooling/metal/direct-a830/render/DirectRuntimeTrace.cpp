/* SPDX-License-Identifier: MIT */
#include "DirectRuntimeTrace.hpp"
#include "DirectBuildTag.h"
#include "compiler/shader_enums.h"

#include <os/log.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <condition_variable>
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

std::string default_trace_path(const char* env_name, const char* fallback)
{
    const char* value = std::getenv(env_name);
    return (value && *value) ? std::string(value) : std::string(fallback);
}

uint64_t monotonic_ns_default()
{
    timespec time{};
    clock_gettime(CLOCK_MONOTONIC, &time);
    return uint64_t(time.tv_sec) * 1000000000ull + uint64_t(time.tv_nsec);
}

int64_t wall_us_default()
{
    timespec time{};
    clock_gettime(CLOCK_REALTIME, &time);
    return int64_t(time.tv_sec) * 1000000ll + int64_t(time.tv_nsec / 1000);
}

std::string local_tz_offset(int64_t epoch_us)
{
    time_t sec = time_t(epoch_us / 1000000ll);
    if (epoch_us % 1000000ll < 0)
        --sec;
    struct tm local{};
    localtime_r(&sec, &local);
    char tz[16] = {};
    if (std::strftime(tz, sizeof(tz), "%z", &local) == 0)
        return "+0000";
    return tz;
}

std::atomic<uint32_t> active_captures{};
std::atomic<uint32_t> active_heap_captures{};
struct ActiveEntry {
    RuntimeTrace* trace;
    size_t users = 0;
};
std::mutex active_mutex;
std::condition_variable active_idle;
std::vector<std::shared_ptr<ActiveEntry>> active_traces;
struct AcquiredTrace {
    std::shared_ptr<ActiveEntry> entry;
    RuntimeTrace* trace;
};

void register_trace(RuntimeTrace* trace)
{
    std::lock_guard lock(active_mutex);
    active_traces.push_back(std::make_shared<ActiveEntry>(ActiveEntry{trace}));
    active_captures.fetch_add(1, std::memory_order_release);
}

void unregister_trace(RuntimeTrace* trace, bool wait)
{
    std::shared_ptr<ActiveEntry> found;
    std::unique_lock lock(active_mutex);
    const auto it = std::ranges::find_if(active_traces, [&](const auto& entry) {
        return entry->trace == trace;
    });
    if (it == active_traces.end())
        return;
    found = *it;
    active_traces.erase(it);
    active_captures.fetch_sub(1, std::memory_order_release);
    if (wait)
        active_idle.wait(lock, [&] { return found->users == 0; });
}

std::vector<AcquiredTrace> acquire_traces()
{
    std::lock_guard lock(active_mutex);
    std::vector<AcquiredTrace> result;
    result.reserve(active_traces.size());
    for (const auto& entry : active_traces) {
        ++entry->users;
        result.push_back({entry, entry->trace});
    }
    return result;
}

void release_traces(const std::vector<AcquiredTrace>& traces)
{
    std::lock_guard lock(active_mutex);
    for (const auto& item : traces)
        if (--item.entry->users == 0)
            active_idle.notify_all();
}

struct PreparedTrace {
    std::shared_ptr<const PipelineTrace> pipeline;
    std::vector<uint8_t> vertex_buffers;
};
thread_local PreparedTrace prepared;

const char* interpolation_name(gfx::Interpolation interpolation)
{
    switch (interpolation) {
    case gfx::Interpolation::flat: return "flat";
    case gfx::Interpolation::no_perspective: return "noperspective";
    default: return "perspective";
    }
}

std::string component_mask(uint8_t mask)
{
    std::string result;
    for (unsigned i = 0; i < 4; ++i)
        if (mask & (1u << i))
            result += "xyzw"[i];
    return result.empty() ? "none" : result;
}

void append_scalar(std::string& line, const TraceConstant& constant, uint64_t bits, unsigned lane)
{
    char value[96];
    const char* type = "x";
    switch (constant.type) {
    case TraceScalar::boolean:
        std::snprintf(value, sizeof(value), "%u", unsigned(bits != 0));
        type = "b";
        break;
    case TraceScalar::signed_int: {
        int64_t number = int64_t(bits);
        if (constant.width == 1) number = int8_t(number);
        if (constant.width == 2) number = int16_t(number);
        if (constant.width == 4) number = int32_t(number);
        std::snprintf(value, sizeof(value), "%lld", (long long)number);
        type = "i";
        break;
    }
    case TraceScalar::unsigned_int:
        std::snprintf(value, sizeof(value), "%llu", (unsigned long long)bits);
        type = "u";
        break;
    case TraceScalar::floating:
        if (constant.width == 4) {
            const uint32_t raw = uint32_t(bits);
            float number;
            std::memcpy(&number, &raw, sizeof(number));
            std::snprintf(value, sizeof(value), "%.9g", number);
        } else if (constant.width == 8) {
            double number;
            std::memcpy(&number, &bits, sizeof(number));
            std::snprintf(value, sizeof(value), "%.17g", number);
        } else if (constant.width == 2) {
            const uint16_t raw = uint16_t(bits);
            _Float16 number;
            std::memcpy(&number, &raw, sizeof(number));
            std::snprintf(value, sizeof(value), "%.6g", float(number));
        } else {
            std::snprintf(value, sizeof(value), "%llx", (unsigned long long)bits);
        }
        type = "f";
        break;
    default:
        std::snprintf(value, sizeof(value), "%llx", (unsigned long long)bits);
        break;
    }
    line += (line.empty() || line.back() == '=' ? "" : ",");
    line += std::to_string(constant.index);
    if (constant.components > 1)
        line += "[" + std::to_string(lane) + "]";
    if (!constant.name.empty())
        line += "(" + constant.name + ")";
    line += ":";
    line += type;
    line += value;
}

void append_constant(std::string& line, const TraceConstant& constant)
{
    if (constant.bytes.size() != size_t(constant.width) * constant.components) {
        append_scalar(line, constant, constant.value, 0);
        return;
    }
    for (unsigned lane = 0; lane < constant.components; ++lane) {
        uint64_t bits = 0;
        std::memcpy(&bits, constant.bytes.data() + lane * constant.width, constant.width);
        append_scalar(line, constant, bits, lane);
    }
}

void append_varyings(std::string& line, std::string_view direction,
                     const std::vector<gfx::Varying>& varyings)
{
    bool first = true;
    for (const auto& varying : varyings) {
        if (varying.slot < VARYING_SLOT_VAR0)
            continue;
        line += first ? " varyings=" : ",";
        first = false;
        line += std::string(direction) + "(user" +
                std::to_string(varying.slot - VARYING_SLOT_VAR0) + "@" +
                std::to_string(varying.location) + "." + component_mask(varying.components) +
                ":r" + std::to_string(varying.regid) + ":" +
                interpolation_name(varying.interpolation) + ")";
    }
    if (first)
        line += " varyings=none";
}

struct ParsedTrigger {
    int frames = 3;
    std::string match;
    bool descriptors = false;
    bool programs = false;
    bool heap = false;
    bool submits = false;
    bool split = false;
    uint32_t ablate = PIANO_BRSP_ABLATE_NONE;
};

// Whitespace- or newline-separated key=value tokens; unknown keys and
// unparsable values fall back to defaults.
ParsedTrigger parse_trigger(const std::string& path)
{
    ParsedTrigger out;
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return out;
    std::array<char, kTriggerReadLimit> bytes{};
    file.read(bytes.data(), bytes.size());
    std::string_view text(bytes.data(), size_t(file.gcount()));
    const auto is_space = [](char c) { return static_cast<unsigned char>(c) <= ' '; };
    bool frames_specified = false;
    bool has_trace_key = false;
    bool has_control_key = false;
    size_t at = 0;
    while (at < text.size())
    {
        while (at < text.size() && is_space(text[at]))
            ++at;
        const size_t start = at;
        while (at < text.size() && !is_space(text[at]))
            ++at;
        const auto token = text.substr(start, at - start);
        const auto equals = token.find('=');
        if (equals == std::string_view::npos)
            continue;
        const auto key = token.substr(0, equals);
        const auto value = token.substr(equals + 1);
        if (key == "frames")
        {
            frames_specified = true;
            has_trace_key = true;
            try
            {
                size_t consumed = 0;
                const std::string number(value);
                const auto parsed = std::stoi(number, &consumed);
                out.frames = consumed == number.size() ? std::clamp(parsed, 0, 100000) : 3;
            }
            catch (const std::exception&)
            {
                out.frames = 3;
            }
        }
        else if (key == "match")
        {
            has_trace_key = true;
            out.match = std::string(value);
        }
        else if (key == "descriptors")
        {
            has_trace_key = true;
            out.descriptors = value == "1";
        }
        else if (key == "programs")
        {
            has_trace_key = true;
            out.programs = value == "1";
        }
        else if (key == "heap")
        {
            has_trace_key = true;
            out.heap = value == "1";
        }
        else if (key == "submits")
        {
            has_trace_key = true;
            out.submits = value == "1";
        }
        else if (key == "split")
        {
            has_control_key = true;
            out.split = value == "1";
        }
        else if (key == "ablate")
        {
            has_control_key = true;
            out.ablate = RuntimeTrace::parse_ablate_mask(value);
        }
    }
    // Control-only triggers (e.g. `ablate=A` alone) emit one confirmation
    // capture header without dumping 3 frames of pass details.
    if (has_control_key && !frames_specified && !has_trace_key)
        out.frames = 0;
    return out;
}

} // namespace

RuntimeTrace::RuntimeTrace()
    : clock_(monotonic_ns_default),
      wall_clock_(wall_us_default),
      trigger_path_(default_trace_path("PIANO_DIRECT_TRACE_TRIGGER", kDefaultTrigger)),
      output_path_(default_trace_path("PIANO_DIRECT_TRACE_OUTPUT", kDefaultOutput)),
      log_(os_log_create("com.unixnu.piano.direct", "trace"))
{
}

RuntimeTrace::~RuntimeTrace()
{
    unregister_trace(this, true);
    std::lock_guard lock(mutex_);
    if (heap_registered_)
    {
        active_heap_captures.fetch_sub(1, std::memory_order_release);
        heap_registered_ = false;
    }
    if (output_)
        std::fclose(static_cast<FILE*>(output_));
}

uint32_t RuntimeTrace::parse_ablate_mask(std::string_view value)
{
    if (value.empty() || value == "0" || value == "none" || value == "NONE")
        return PIANO_BRSP_ABLATE_NONE;
    uint32_t mask = PIANO_BRSP_ABLATE_NONE;
    for (char c : value)
    {
        if (c >= 'a' && c <= 'g')
            c = char(c - 'a' + 'A');
        switch (c)
        {
        case 'A': mask |= PIANO_BRSP_ABLATE_A; break;
        case 'B': mask |= PIANO_BRSP_ABLATE_B; break;
        case 'C': mask |= PIANO_BRSP_ABLATE_C; break;
        case 'D': mask |= PIANO_BRSP_ABLATE_D; break;
        case 'E': mask |= PIANO_BRSP_ABLATE_E; break;
        case 'F': mask |= PIANO_BRSP_ABLATE_F; break;
        case 'G': mask |= PIANO_BRSP_ABLATE_G; break;
        default: break;
        }
    }
    return mask;
}

std::string RuntimeTrace::format_ablate_mask(uint32_t mask)
{
    std::string out;
    if (mask & PIANO_BRSP_ABLATE_A) out += 'A';
    if (mask & PIANO_BRSP_ABLATE_B) out += 'B';
    if (mask & PIANO_BRSP_ABLATE_C) out += 'C';
    if (mask & PIANO_BRSP_ABLATE_D) out += 'D';
    if (mask & PIANO_BRSP_ABLATE_E) out += 'E';
    if (mask & PIANO_BRSP_ABLATE_F) out += 'F';
    if (mask & PIANO_BRSP_ABLATE_G) out += 'G';
    return out.empty() ? std::string("none") : out;
}

void RuntimeTrace::set_trigger_path(std::string path)
{
    std::lock_guard lock(mutex_);
    trigger_path_ = std::move(path);
    state_ = State::idle;
    next_check_ns_ = 0;
    clear_controls_locked();
}

void RuntimeTrace::set_output_path(std::string path)
{
    std::lock_guard lock(mutex_);
    output_path_ = std::move(path);
}

void RuntimeTrace::set_clock(std::function<uint64_t()> clock)
{
    std::lock_guard lock(mutex_);
    clock_ = clock ? std::move(clock) : monotonic_ns_default;
    next_check_ns_ = 0;
}

void RuntimeTrace::set_wall_clock(std::function<int64_t()> clock)
{
    std::lock_guard lock(mutex_);
    wall_clock_ = clock ? std::move(clock) : wall_us_default;
}

void RuntimeTrace::set_heap_byte_limit(size_t bytes)
{
    std::lock_guard lock(mutex_);
    heap_byte_limit_ = bytes;
}

void RuntimeTrace::set_output_byte_limit(size_t bytes)
{
    std::lock_guard lock(mutex_);
    output_byte_limit_ = bytes;
}

void RuntimeTrace::set_max_file_bytes(size_t bytes)
{
    std::lock_guard lock(mutex_);
    max_file_bytes_ = bytes;
}

void RuntimeTrace::apply_controls_locked(uint32_t ablate, bool split, long sec, long nsec, uint64_t ino, int64_t size)
{
    ablate_mask_.store(ablate, std::memory_order_release);
    split_.store(split, std::memory_order_release);
    live_controls_.store(ablate != PIANO_BRSP_ABLATE_NONE || split, std::memory_order_release);
    control_stat_valid_ = true;
    control_mtime_sec_ = sec;
    control_mtime_nsec_ = nsec;
    control_ino_ = ino;
    control_size_ = size;
}

void RuntimeTrace::clear_controls_locked()
{
    ablate_mask_.store(PIANO_BRSP_ABLATE_NONE, std::memory_order_release);
    split_.store(false, std::memory_order_release);
    live_controls_.store(false, std::memory_order_release);
    control_stat_valid_ = false;
    control_mtime_sec_ = 0;
    control_mtime_nsec_ = 0;
    control_ino_ = 0;
    control_size_ = 0;
}

bool RuntimeTrace::control_stat_matches_locked(long sec, long nsec, uint64_t ino, int64_t size) const
{
    return control_stat_valid_ && control_mtime_sec_ == sec && control_mtime_nsec_ == nsec &&
           control_ino_ == ino && control_size_ == size;
}

void RuntimeTrace::refresh_controls()
{
    if (!live_controls_.load(std::memory_order_acquire))
        return;
    std::lock_guard lock(mutex_);
    if (!live_controls_.load(std::memory_order_relaxed))
        return;
    struct stat info{};
    const bool present = stat(trigger_path_.c_str(), &info) == 0 && S_ISREG(info.st_mode);
    if (!present)
    {
        clear_controls_locked();
        if (state_ == State::done)
            state_ = State::idle;
        return;
    }
    if (control_stat_matches_locked(info.st_mtimespec.tv_sec, info.st_mtimespec.tv_nsec,
                                    uint64_t(info.st_ino), int64_t(info.st_size)))
        return;
    const auto parsed = parse_trigger(trigger_path_);
    apply_controls_locked(parsed.ablate, parsed.split, info.st_mtimespec.tv_sec, info.st_mtimespec.tv_nsec,
                          uint64_t(info.st_ino), int64_t(info.st_size));
}

bool RuntimeTrace::check()
{
    std::lock_guard lock(mutex_);
    const auto now = clock_();
    const bool has_controls = live_controls_.load(std::memory_order_relaxed);
    if (!has_controls && now < next_check_ns_)
        return false; // absent file = zero work beyond the rate-limited stat
    if (now >= next_check_ns_)
        next_check_ns_ = now + kRateNs;
    struct stat info{};
    const bool present = stat(trigger_path_.c_str(), &info) == 0 && S_ISREG(info.st_mode);
    if (!present)
    {
        // Removing the trigger restores normal behaviour immediately while a
        // running capture keeps its quota: deleting the trigger while the
        // capture is active never cancels it.
        clear_controls_locked();
        if (state_ == State::done)
            state_ = State::idle;
        return false;
    }
    if (state_ == State::active)
    {
        if (!control_stat_matches_locked(info.st_mtimespec.tv_sec, info.st_mtimespec.tv_nsec,
                                         uint64_t(info.st_ino), int64_t(info.st_size)))
        {
            const auto parsed = parse_trigger(trigger_path_);
            apply_controls_locked(parsed.ablate, parsed.split, info.st_mtimespec.tv_sec, info.st_mtimespec.tv_nsec,
                                  uint64_t(info.st_ino), int64_t(info.st_size));
        }
        // Remember the newest mtime so a touch during the capture re-arms
        // immediately after the capture ends.
        mtime_sec_ = info.st_mtimespec.tv_sec;
        mtime_nsec_ = info.st_mtimespec.tv_nsec;
        return false;
    }
    if (state_ == State::done && info.st_mtimespec.tv_sec == mtime_sec_ && info.st_mtimespec.tv_nsec == mtime_nsec_)
    {
        if (!control_stat_matches_locked(info.st_mtimespec.tv_sec, info.st_mtimespec.tv_nsec,
                                         uint64_t(info.st_ino), int64_t(info.st_size)))
        {
            const auto parsed = parse_trigger(trigger_path_);
            apply_controls_locked(parsed.ablate, parsed.split, info.st_mtimespec.tv_sec, info.st_mtimespec.tv_nsec,
                                  uint64_t(info.st_ino), int64_t(info.st_size));
        }
        return false; // one touch = one capture, re-arm only on mtime change
    }
    return arm_locked();
}

bool RuntimeTrace::check_heap()
{
    std::lock_guard lock(mutex_);
    if (state_ == State::active)
        return false;
    const auto now = clock_();
    if (now < next_check_ns_)
        return false;
    next_check_ns_ = now + kRateNs;
    struct stat info{};
    const bool present = stat(trigger_path_.c_str(), &info) == 0 && S_ISREG(info.st_mode);
    if (!present)
    {
        clear_controls_locked();
        if (state_ == State::done)
            state_ = State::idle;
        return false;
    }
    if (state_ == State::done && info.st_mtimespec.tv_sec == mtime_sec_ && info.st_mtimespec.tv_nsec == mtime_nsec_)
        return false;
    auto parsed = parse_trigger(trigger_path_);
    if (!parsed.heap)
    {
        // Leave non-heap trigger files for submit()'s check() so shader/pass
        // captures keep their exact submit-boundary semantics.
        next_check_ns_ = 0;
        return false;
    }
    return arm_parsed_locked(parsed.frames, std::move(parsed.match), parsed.descriptors, parsed.programs,
                             parsed.heap, parsed.submits, parsed.split, parsed.ablate);
}

bool RuntimeTrace::arm_locked()
{
    auto parsed = parse_trigger(trigger_path_);
    return arm_parsed_locked(parsed.frames, std::move(parsed.match), parsed.descriptors, parsed.programs,
                             parsed.heap, parsed.submits, parsed.split, parsed.ablate);
}

bool RuntimeTrace::arm_parsed_locked(int frames, std::string pattern, bool descriptors, bool programs,
                                     bool heap, bool submits, bool split, uint32_t ablate)
{
    state_ = State::active;
    frames_left_ = frames;
    match_ = std::move(pattern);
    descriptors_ = descriptors;
    programs_ = programs;
    submits_ = submits;
    heap_ = heap;
    heap_bytes_ = 0;
    heap_truncated_ = false;
    output_bytes_ = 0;
    output_truncated_ = false;
    file_cap_exhausted_ = false;
    effective_output_limit_ = output_byte_limit_;
    pass_seq_ = 0;
    submit_seq_ = 0;
    traced_pipelines_.clear();
    ++captures_;
    mtime_sec_ = 0;
    mtime_nsec_ = 0;
    struct stat info{};
    if (stat(trigger_path_.c_str(), &info) == 0)
    {
        mtime_sec_ = info.st_mtimespec.tv_sec;
        mtime_nsec_ = info.st_mtimespec.tv_nsec;
        apply_controls_locked(ablate, split, info.st_mtimespec.tv_sec, info.st_mtimespec.tv_nsec,
                              uint64_t(info.st_ino), int64_t(info.st_size));
    }
    else
    {
        clear_controls_locked();
    }
    open_failed_ = false;
    output_ = std::fopen(output_path_.c_str(), "a"); // O_APPEND semantics
    if (output_)
    {
        std::setvbuf(static_cast<FILE*>(output_), nullptr, _IOLBF, 4096);
        if (max_file_bytes_ > 0)
        {
            struct stat out_stat{};
            const size_t existing = (fstat(fileno(static_cast<FILE*>(output_)), &out_stat) == 0 && out_stat.st_size > 0)
                                        ? size_t(out_stat.st_size)
                                        : 0;
            const size_t remaining = existing < max_file_bytes_ ? (max_file_bytes_ - existing) : 0;
            effective_output_limit_ = output_byte_limit_ > 0 ? std::min(output_byte_limit_, remaining) : remaining;
            if (remaining == 0)
            {
                file_cap_exhausted_ = true;
                output_truncated_ = true;
                std::fclose(static_cast<FILE*>(output_));
                output_ = nullptr;
            }
        }
    }
    else
    {
        open_failed_ = true;
    }
    std::string header = "capture pid=" + std::to_string(getpid()) + " name=" +
                         (getprogname() ? getprogname() : "?") + " build=render:" PIANO_DIRECT_BUILD_TAG +
                         " out=" + output_path_ + " frames=" + std::to_string(frames_left_) +
                         " match=" + match_ + (descriptors_ ? " descriptors=1" : "") +
                         (heap_ ? " heap=1" : "") +
                         (programs_ ? " programs=1" : "") +
                         (submits_ ? (" submits=1 wall_tz=" + local_tz_offset(wall_clock_())) : "") +
                         (split ? " split=1" : "") +
                         (ablate ? (" ablate=" + format_ablate_mask(ablate)) : "");
    if (file_cap_exhausted_)
        header += " file-cap-exhausted=" + std::to_string(max_file_bytes_);
    if (open_failed_)
        header += " open-failed=errno=" + std::to_string(errno) + " os-log-fallback";
    emit_locked(header, true);
    if (frames_left_ == 0)
    {
        close_locked(); // frames=0 traces nothing
    }
    else
    {
        register_trace(this);
        if (heap_)
        {
            active_heap_captures.fetch_add(1, std::memory_order_release);
            heap_registered_ = true;
        }
    }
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
    return state_ == State::active && frames_left_ > 0 && !output_truncated_;
}

bool RuntimeTrace::has_match() const
{
    std::lock_guard lock(mutex_);
    return !match_.empty();
}

bool RuntimeTrace::matches_locked(std::string_view vertex_name, std::string_view fragment_name) const
{
    if (state_ != State::active || frames_left_ <= 0 || match_.empty())
        return false;
    return vertex_name.find(match_) != std::string_view::npos ||
           fragment_name.find(match_) != std::string_view::npos;
}

bool RuntimeTrace::matches(std::string_view vertex_name, std::string_view fragment_name)
{
    std::lock_guard lock(mutex_);
    if (!matches_locked(vertex_name, fragment_name))
        return false;
    if (prepared.pipeline && prepared.pipeline->vertex_name == vertex_name &&
        prepared.pipeline->fragment_name == fragment_name)
        trace_pipeline_locked(*prepared.pipeline, "first-draw", prepared.vertex_buffers);
    return true;
}

bool RuntimeTrace::any_capturing()
{
    return active_captures.load(std::memory_order_acquire) != 0;
}

bool RuntimeTrace::any_heap_capturing()
{
    return active_heap_captures.load(std::memory_order_acquire) != 0;
}

void RuntimeTrace::emit_heap(std::string_view line)
{
    if (!any_heap_capturing())
        return;
    const auto traces = acquire_traces();
    for (const auto& item : traces)
        item.trace->emit_heap_line(line);
    release_traces(traces);
}

void RuntimeTrace::emit_heap_lines(std::span<const std::string> lines)
{
    if (lines.empty() || !any_heap_capturing())
        return;
    const auto traces = acquire_traces();
    for (const auto& item : traces)
    {
        std::lock_guard lock(item.trace->mutex_);
        for (const auto& line : lines)
            if (!item.trace->emit_heap_locked(line))
                break;
    }
    release_traces(traces);
}

bool RuntimeTrace::emit_heap_line(std::string_view line)
{
    std::lock_guard lock(mutex_);
    return emit_heap_locked(line);
}

bool RuntimeTrace::emit_heap_locked(std::string_view line)
{
    if (state_ != State::active || frames_left_ <= 0 || !heap_ || heap_truncated_)
        return false;
    const size_t needed = line.size() + 1;
    if (heap_byte_limit_ > 0 && (needed > heap_byte_limit_ || heap_bytes_ > heap_byte_limit_ - needed))
    {
        heap_truncated_ = true;
        emit_locked("heap-truncated bytes=" + std::to_string(heap_bytes_) +
                    " limit=" + std::to_string(heap_byte_limit_), true);
        if (heap_registered_)
        {
            active_heap_captures.fetch_sub(1, std::memory_order_release);
            heap_registered_ = false;
        }
        return false;
    }
    heap_bytes_ += needed;
    return emit_locked(line);
}

void RuntimeTrace::pipeline_created(std::shared_ptr<const PipelineTrace> pipeline)
{
    if (!pipeline || !any_capturing())
        return;
    const auto traces = acquire_traces();
    for (const auto& item : traces)
        item.trace->trace_pipeline(*pipeline, "creation", {});
    release_traces(traces);
}

void RuntimeTrace::pipeline_prepared(std::shared_ptr<const PipelineTrace> pipeline,
                                     gfx::Program stage, std::span<const gfx::GpuRange> buffers)
{
    if (!pipeline || !any_capturing())
        return;
    const bool vertex = stage != gfx::Program::Fragment;
    if (!vertex && prepared.pipeline == pipeline)
        return; // Preserve the just-prepared VS bindings until matches().
    prepared.pipeline = std::move(pipeline);
    prepared.vertex_buffers.clear();
    if (!vertex)
        return;
    for (size_t i = 0; i < buffers.size(); ++i)
        if (buffers[i].bytes)
            prepared.vertex_buffers.push_back(uint8_t(i));
}

void RuntimeTrace::trace_pipeline(const PipelineTrace& pipeline, std::string_view origin,
                                  std::span<const uint8_t> vertex_buffers)
{
    std::lock_guard lock(mutex_);
    trace_pipeline_locked(pipeline, origin, vertex_buffers);
}

void RuntimeTrace::trace_pipeline_locked(const PipelineTrace& pipeline, std::string_view origin,
                                         std::span<const uint8_t> vertex_buffers)
{
    if (!matches_locked(pipeline.vertex_name, pipeline.fragment_name) ||
        std::ranges::find(traced_pipelines_, &pipeline) != traced_pipelines_.end())
        return;
    traced_pipelines_.push_back(&pipeline);
    for (size_t i = 0; i < pipeline.stages.size(); ++i) {
        const auto& stage = pipeline.stages[i];
        std::string line = "pipeline origin=" + std::string(origin) +
                           " vs=" + pipeline.vertex_name + " fs=" + pipeline.fragment_name +
                           " stage=" + (i == 0 ? "vs" : "fs") + " fc=";
        for (const auto& constant : stage.constants)
            append_constant(line, constant);
        if (stage.constants.empty())
            line += "none";
        append_varyings(line, i == 0 ? "out" : "in", i == 0 ? stage.outputs : stage.inputs);
        line += " shader-buffers=";
        bool first = true;
        for (unsigned slot = 0; slot < 31; ++slot)
            if (stage.shader_buffers & (1u << slot)) {
                line += (first ? "" : ",") + std::to_string(slot);
                first = false;
            }
        if (first)
            line += "none";
        if (i == 0 && !vertex_buffers.empty()) {
            line += " vertex-buffers=";
            for (size_t j = 0; j < vertex_buffers.size(); ++j)
                line += (j ? "," : "") + std::to_string(vertex_buffers[j]);
        }
        emit_locked(line);
    }
}

bool RuntimeTrace::descriptors() const
{
    std::lock_guard lock(mutex_);
    return state_ == State::active && frames_left_ > 0 && descriptors_ && !output_truncated_;
}

bool RuntimeTrace::programs() const
{
    std::lock_guard lock(mutex_);
    return state_ == State::active && frames_left_ > 0 && programs_ && !output_truncated_;
}

bool RuntimeTrace::submits() const
{
    std::lock_guard lock(mutex_);
    return state_ == State::active && frames_left_ > 0 && submits_ && !output_truncated_;
}

bool RuntimeTrace::pass_detail_enabled() const
{
    std::lock_guard lock(mutex_);
    return state_ == State::active && frames_left_ > 0 && !output_truncated_ &&
           (!submits_ || !match_.empty() || descriptors_ || programs_);
}

bool RuntimeTrace::heap() const
{
    std::lock_guard lock(mutex_);
    return state_ == State::active && frames_left_ > 0 && heap_ && !heap_truncated_;
}

void RuntimeTrace::close_locked()
{
    emit_locked("capture-end captures=" + std::to_string(captures_), true);
    if (output_)
    {
        std::fclose(static_cast<FILE*>(output_));
        output_ = nullptr;
    }
    state_ = State::done;
    if (heap_registered_)
    {
        active_heap_captures.fetch_sub(1, std::memory_order_release);
        heap_registered_ = false;
    }
    unregister_trace(this, false);
}

bool RuntimeTrace::emit(std::string_view line)
{
    std::lock_guard lock(mutex_);
    return emit_locked(line);
}

uint64_t RuntimeTrace::next_pass_id()
{
    std::lock_guard lock(mutex_);
    return ++pass_seq_;
}

uint64_t RuntimeTrace::next_submit_id()
{
    std::lock_guard lock(mutex_);
    return ++submit_seq_;
}

int64_t RuntimeTrace::wall_us() const
{
    std::lock_guard lock(mutex_);
    return wall_clock_();
}

std::string RuntimeTrace::format_wall_time_us(int64_t epoch_us)
{
    time_t sec = time_t(epoch_us / 1000000ll);
    int64_t usec = epoch_us % 1000000ll;
    if (usec < 0)
    {
        usec += 1000000ll;
        --sec;
    }
    struct tm local{};
    localtime_r(&sec, &local);
    char buf[48];
    std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%06lld",
                  local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                  local.tm_hour, local.tm_min, local.tm_sec, (long long)usec);
    return buf;
}

void RuntimeTrace::write_raw_locked(std::string_view line)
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

bool RuntimeTrace::emit_locked(std::string_view line, bool control_line)
{
    if (control_line)
    {
        write_raw_locked(line);
        return true;
    }
    if (output_truncated_)
        return false;
    const size_t needed = line.size() + 1;
    if (effective_output_limit_ > 0 &&
        (needed > effective_output_limit_ || output_bytes_ > effective_output_limit_ - needed))
    {
        output_truncated_ = true;
        write_raw_locked("trace-truncated bytes=" + std::to_string(output_bytes_) +
                         " limit=" + std::to_string(effective_output_limit_));
        return false;
    }
    output_bytes_ += needed;
    write_raw_locked(line);
    return true;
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

uint64_t RuntimeTrace::heap_bytes() const
{
    std::lock_guard lock(mutex_);
    return heap_bytes_;
}

bool RuntimeTrace::heap_truncated() const
{
    std::lock_guard lock(mutex_);
    return heap_truncated_;
}

uint64_t RuntimeTrace::output_bytes() const
{
    std::lock_guard lock(mutex_);
    return output_bytes_;
}

bool RuntimeTrace::output_truncated() const
{
    std::lock_guard lock(mutex_);
    return output_truncated_;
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
