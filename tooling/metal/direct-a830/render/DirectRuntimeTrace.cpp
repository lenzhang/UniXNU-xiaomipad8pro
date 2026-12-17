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

uint64_t monotonic_ns_default()
{
    timespec time{};
    clock_gettime(CLOCK_MONOTONIC, &time);
    return uint64_t(time.tv_sec) * 1000000000ull + uint64_t(time.tv_nsec);
}

std::atomic<uint32_t> active_captures{};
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

RuntimeTrace::~RuntimeTrace()
{
    unregister_trace(this, true);
    std::lock_guard lock(mutex_);
    if (output_)
        std::fclose(static_cast<FILE*>(output_));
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
    traced_pipelines_.clear();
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
    else
        register_trace(this);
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
    unregister_trace(this, false);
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
