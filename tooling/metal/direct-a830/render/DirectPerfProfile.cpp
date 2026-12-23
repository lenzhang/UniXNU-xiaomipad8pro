// SPDX-License-Identifier: MIT
#include "DirectPerfProfile.hpp"
#include "../RegisterPack.hpp"
#include "adreno_pm4.xml.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <os/log.h>
#include <sys/stat.h>
#include <unistd.h>

// The Direct dylib carries this marker; tooling/k27/check-gpu-abi-match.py reports whether the kernel collection beside
// it answers NativeAdrenoMethodPerfCounters (piano-a830-perfctr) or the profile will stay off.
extern "C" __attribute__((used, visibility("default"))) const char piano_a830_perfctr_client_marker[] =
    "piano-a830-perfctr-client=1";

namespace piano::a830::render::perf {
namespace {

using a830::detail::Packet;
using a830::detail::read_packet;

constexpr uint64_t clock_frequency = 19'200'000;
constexpr uint64_t clock_mask = (uint64_t{1} << 48) - 1;
// Mesa tu_query_pool.cc: the timestamp read (CP_ALWAYS_ON_COUNTER, CNT 2, 64B) and the raw counter read (counter_reg_lo,
// 64B: one 64-bit value, "Number of registers/dwords copied is max(CNT, 1). With 64B it gets rounded" adreno_pm4.xml).
constexpr uint32_t clock_read = CP_REG_TO_MEM_0_REG(__CP_ALWAYS_ON_COUNTER<A8XX>({}).reg) | CP_REG_TO_MEM_0_CNT(2) |
                                CP_REG_TO_MEM_0_64B;
constexpr uint32_t counter_read(uint16_t reg) { return CP_REG_TO_MEM_0_REG(reg) | CP_REG_TO_MEM_0_64B; }
constexpr uint32_t accumulate = CP_MEM_TO_MEM_0_WAIT_FOR_MEM_WRITES | CP_MEM_TO_MEM_0_DOUBLE | CP_MEM_TO_MEM_0_NEG_C;

void qword(std::vector<uint32_t>& out, uint64_t value)
{
    out.push_back(uint32_t(value));
    out.push_back(uint32_t(value >> 32));
}

// emit_counter_barrier (tu_query_pool.cc:606-614): WFI, then CP_BARRIER(1) on A8XX.
void barrier(std::vector<uint32_t>& out)
{
    out.insert(out.end(), {pm4_pkt7_hdr(CP_WAIT_FOR_IDLE, 0), pm4_pkt7_hdr(CP_BARRIER, 1), 1u});
}

void reads(std::vector<uint32_t>& out, std::span<const uint16_t> registers, uint64_t base)
{
    out.insert(out.end(), {pm4_pkt7_hdr(CP_REG_TO_MEM, 3), clock_read});
    qword(out, base);
    for (size_t i = 0; i < registers.size(); ++i) {
        out.insert(out.end(), {pm4_pkt7_hdr(CP_REG_TO_MEM, 3), counter_read(registers[i])});
        qword(out, base + (i + 1) * sizeof(uint64_t));
    }
}

void emit_begin(std::vector<uint32_t>& out, std::span<const uint16_t> registers, uint64_t samples, Site site)
{
    barrier(out);
    reads(out, registers, samples + begin_offset(site));
}

// emit_end_perf_query_raw (tu_query_pool.cc:1786-1845): barrier, end reads, barrier, result += end - begin, wait.
void emit_end(std::vector<uint32_t>& out, std::span<const uint16_t> registers, uint64_t samples, Site site)
{
    barrier(out);
    reads(out, registers, samples + end_offset(site));
    barrier(out);
    for (size_t v = 0; v < registers.size() + 1; ++v) {
        const uint64_t at = v * sizeof(uint64_t);
        out.insert(out.end(), {pm4_pkt7_hdr(CP_MEM_TO_MEM, 9), accumulate});
        qword(out, samples + sum_offset(site) + at);
        qword(out, samples + sum_offset(site) + at);
        qword(out, samples + end_offset(site) + at);
        qword(out, samples + begin_offset(site) + at);
    }
    out.push_back(pm4_pkt7_hdr(CP_WAIT_MEM_WRITES, 0));
}

uint64_t address(std::span<const uint32_t> words) { return words[0] | (uint64_t(words[1]) << 32); }

// The target a packet calls, if any: 1 rendering, 2 binning.
int target(const Packet& p, uint64_t render_ib, uint64_t binning_ib)
{
    if (p.register_write || p.id != CP_INDIRECT_BUFFER || p.payload.size() != 3)
        return 0;
    const auto at = address(p.payload);
    if (render_ib && at == render_ib)
        return 1;
    if (binning_ib && at == binning_ib)
        return 2;
    return 0;
}

// The end of a conditional body that starts after this packet, or 0.
size_t conditional_body(const Packet& p)
{
    if (p.register_write)
        return 0;
    if (p.id == CP_COND_REG_EXEC && p.payload.size() == 2)
        return p.payload[1];
    if (p.id == CP_COND_EXEC && p.payload.size() == 6)
        return p.payload[5];
    return 0;
}

bool writes_samples(const Packet& p, uint64_t samples)
{
    if (p.register_write)
        return false;
    if (p.id == CP_REG_TO_MEM && p.payload.size() == 3) {
        const auto at = address(p.payload.subspan(1));
        return at >= samples && at < samples + sample_bytes;
    }
    return false;
}

} // namespace

const char* refusal_name(Refusal r)
{
    switch (r) {
    case Refusal::none: return "none";
    case Refusal::no_call: return "no_call";
    case Refusal::conditional: return "conditional";
    case Refusal::nested: return "nested";
    case Refusal::too_large: return "too_large";
    case Refusal::malformed: return "malformed";
    }
    return "?";
}

size_t Insertions::shift(size_t offset, bool range_end) const
{
    size_t added = 0;
    for (const auto& [where, count] : at)
        if (where < offset || (where == offset && !range_end))
            added += count;
    return added;
}

Refusal instrument(std::span<const uint32_t> words, uint64_t render_ib, uint64_t binning_ib, uint64_t samples,
                   std::span<const uint16_t> registers, size_t max_words, std::vector<uint32_t>& out, Wraps& wraps,
                   Insertions* insertions)
{
    out.clear();
    wraps = {};
    if (insertions)
        insertions->at.clear();
    if (registers.size() != counters.size() || !render_ib)
        return Refusal::malformed;
    // First pass: find the calls and refuse what a bracket would break.
    struct Call { size_t at, words; Site site; };
    std::vector<Call> calls;
    std::vector<size_t> bodies;   // ends of the open conditional bodies
    auto rest = words;
    Packet p{};
    while (!rest.empty()) {
        const size_t at = size_t(rest.data() - words.data());
        while (!bodies.empty() && bodies.back() <= at)
            bodies.pop_back();
        if (!read_packet(rest, p))
            return Refusal::malformed;
        const size_t next = size_t(rest.data() - words.data());
        if (writes_samples(p, samples) ||
            (!p.register_write && p.id == CP_REG_TO_MEM && p.payload.size() == 3 &&
             p.payload[0] == counter_read(registers[0])))
            return Refusal::nested;
        if (const int t = target(p, render_ib, binning_ib)) {
            if (!bodies.empty())
                return Refusal::conditional;
            calls.push_back({at, next - at, t == 1 ? Site::rendering : Site::binning});
        }
        if (const size_t body = conditional_body(p))
            bodies.push_back(next + body);
    }
    if (calls.empty())
        return Refusal::no_call;
    const size_t total = words.size() + calls.size() * (begin_words + end_words);
    if (total > max_words)
        return Refusal::too_large;
    out.reserve(total);
    size_t copied = 0;
    for (const auto& call : calls) {
        out.insert(out.end(), words.begin() + std::ptrdiff_t(copied), words.begin() + std::ptrdiff_t(call.at));
        emit_begin(out, registers, samples, call.site);
        out.insert(out.end(), words.begin() + std::ptrdiff_t(call.at),
                   words.begin() + std::ptrdiff_t(call.at + call.words));
        emit_end(out, registers, samples, call.site);
        copied = call.at + call.words;
        ++(call.site == Site::rendering ? wraps.rendering : wraps.binning);
        if (insertions) {
            insertions->at.push_back({call.at, begin_words});
            insertions->at.push_back({call.at + call.words, end_words});
        }
    }
    out.insert(out.end(), words.begin() + std::ptrdiff_t(copied), words.end());
    return Refusal::none;
}

Shape parse(std::span<const uint32_t> words, uint64_t render_ib, uint64_t binning_ib, uint64_t samples,
            std::span<const uint16_t> registers)
{
    Shape shape;
    std::array<std::vector<uint32_t>, 2> begins, ends;
    for (const auto site : {Site::binning, Site::rendering}) {
        emit_begin(begins[size_t(site)], registers, samples, site);
        emit_end(ends[size_t(site)], registers, samples, site);
    }
    const auto matches = [&](size_t at, const std::vector<uint32_t>& expected) {
        return at + expected.size() <= words.size() &&
               std::equal(expected.begin(), expected.end(), words.begin() + std::ptrdiff_t(at));
    };
    const auto fail = [&](const std::string& why, size_t at) {
        shape.error = why + " at word " + std::to_string(at);
        return shape;
    };
    enum class State { outside, begun, called } state = State::outside;
    Site open = Site::rendering;
    size_t at = 0;
    while (at < words.size()) {
        bool matched = false;
        for (const auto site : {Site::binning, Site::rendering}) {
            if (matches(at, begins[size_t(site)])) {
                if (state != State::outside)
                    return fail(state == State::begun ? "nested bracket" : "missing end", at);
                state = State::begun;
                open = site;
                at += begins[size_t(site)].size();
                matched = true;
                break;
            }
            if (matches(at, ends[size_t(site)])) {
                if (state != State::called || open != site)
                    return fail(state == State::outside ? "end without begin" : "end without its call", at);
                state = State::outside;
                ++(site == Site::rendering ? shape.wraps.rendering : shape.wraps.binning);
                at += ends[size_t(site)].size();
                matched = true;
                break;
            }
        }
        if (matched)
            continue;
        auto rest = words.subspan(at);
        Packet p{};
        if (!read_packet(rest, p))
            return fail("unreadable packet", at);
        const size_t next = size_t(rest.data() - words.data());
        if (writes_samples(p, samples))
            return fail("partial bracket", at);
        if (const int t = target(p, render_ib, binning_ib)) {
            const Site site = t == 1 ? Site::rendering : Site::binning;
            if (state == State::outside)
                return fail("call without a bracket", at);
            if (state == State::called)
                return fail("missing end", at);
            if (site != open)
                return fail("bracket of the other site", at);
            state = State::called;
        } else if (state == State::begun) {
            return fail("bracket without its call", at);
        } else if (state == State::called) {
            return fail("missing end", at);
        }
        shape.plain.insert(shape.plain.end(), words.begin() + std::ptrdiff_t(at), words.begin() + std::ptrdiff_t(next));
        at = next;
    }
    if (state != State::outside)
        return fail("missing end", at);
    return shape;
}

std::array<uint64_t, values> sums(const std::byte* cpu, Site site)
{
    std::array<uint64_t, values> out{};
    std::memcpy(out.data(), cpu + sum_offset(site), sizeof(out));
    out[0] &= clock_mask;
    return out;
}

std::string format_line(const Sample& sample, std::span<const uint64_t, values> binning,
                        std::span<const uint64_t, values> rendering, uint64_t chunk_ticks, double t_ms)
{
    char head[256];
    const auto& info = sample.info;
    std::snprintf(head, sizeof(head),
                  "pass %" PRIu64 " t_ms=%.1f mode=%s size=%ux%u draws=%u tiles=%u first_tile=%u ibs=%u calls=b%u/r%u "
                  "chunk_us=%.1f",
                  sample.pass, t_ms, info.mode, info.width, info.height, info.draws, info.tiles, info.first_tile,
                  info.ibs, sample.wraps.binning, sample.wraps.rendering, double(chunk_ticks) * 1e6 / clock_frequency);
    std::string line = head;
    line += " fs=";
    line += info.fragments.empty() ? "none" : info.fragments;
    const auto site = [&](const char* prefix, std::span<const uint64_t, values> v) {
        char text[64];
        std::snprintf(text, sizeof(text), " %s.us=%.1f", prefix, double(v[0]) * 1e6 / clock_frequency);
        line += text;
        for (size_t i = 0; i < counters.size(); ++i) {
            std::snprintf(text, sizeof(text), " %s.%s=%" PRIu64, prefix, counters[i].name, v[i + 1]);
            line += text;
        }
    };
    if (sample.wraps.binning)
        site("b", binning);
    if (sample.wraps.rendering)
        site("r", rendering);
    return line;
}

namespace {

constexpr uint64_t gate_active = 1, gate_off = UINT64_MAX;
constexpr unsigned default_seconds = 20, max_seconds = 600;
constexpr uint64_t default_bytes = 8ull << 20, max_bytes = 64ull << 20;
constexpr uint64_t reserve_bytes = 1024;   // the summary and end lines always fit under the cap
constexpr size_t flush_bytes = 16 * 1024;

[[clang::no_destroy]] std::atomic<Profiler*> g_current{nullptr};
std::atomic<uint64_t> g_gate{2};   // next poll (mach ticks), gate_active, or gate_off

os_log_t log_handle()
{
    static os_log_t handle = os_log_create("com.unixnu.piano.direct", "gpu-profile");
    return handle;
}

// Mesa a8xx_perfcntrs.json order, split in kernel-sized calls.
constexpr size_t first_call = NativeAdrenoAbiPerfMaxEntries;
static_assert(counters.size() > first_call && counters.size() <= 2 * first_call);

} // namespace

Profiler& Profiler::shared() noexcept
{
    if (auto* current = g_current.load(std::memory_order_acquire))
        return *current;
    [[clang::no_destroy]] static Profiler profiler(getprogname(), nullptr);
    Profiler* expected = nullptr;
    g_current.compare_exchange_strong(expected, &profiler, std::memory_order_acq_rel);
    return *g_current.load(std::memory_order_acquire);
}

Profiler::Profiler(const char* program, const char* directory, uid_t owner) noexcept : owner_(owner)
{
    mach_timebase_info_data_t timebase{};
    mach_timebase_info(&timebase);
    second_ = uint64_t(1'000'000'000) * timebase.denom / std::max(timebase.numer, 1u);
    size_t n = 0;
    for (const char* p = program && *program ? program : "unknown"; *p && n + 1 < sizeof(program_); ++p, ++n)
        program_[n] = std::isalnum(static_cast<unsigned char>(*p)) || *p == '-' || *p == '_' || *p == '.' ? *p : '_';
    std::snprintf(trigger_, sizeof(trigger_), "piano-gpu-profile.%s", program_);
    const char* env = directory ? directory : std::getenv("TMPDIR");
    if (env && env[0] == '/')
        std::snprintf(directory_, sizeof(directory_), "%s", env);
    else if (confstr(_CS_DARWIN_USER_TEMP_DIR, directory_, sizeof(directory_)) == 0)
        directory_[0] = 0;
    for (size_t len = std::strlen(directory_); len > 1 && directory_[len - 1] == '/'; --len)
        directory_[len - 1] = 0;
}

Profiler::~Profiler()
{
    stop("exit");
    if (dir_fd_ >= 0)
        close(dir_fd_);
}

Profiler::Scope::Scope(Profiler& profiler) noexcept
    : previous_(g_current.exchange(&profiler, std::memory_order_acq_rel))
{
    g_gate.store(2, std::memory_order_relaxed);
}

Profiler::Scope::~Scope()
{
    g_current.store(previous_, std::memory_order_release);
    g_gate.store(2, std::memory_order_relaxed);
}

bool Profiler::gate() noexcept
{
    const uint64_t g = g_gate.load(std::memory_order_relaxed);
    return g == gate_active || (g != gate_off && mach_absolute_time() >= g);
}

bool Profiler::active(const std::shared_ptr<Transport>& transport) noexcept
{
    std::lock_guard locked(lock_);
    try {
        const uint64_t now = mach_absolute_time();
        if (capturing_ && now >= end_)
            close_locked("time");
        if (capturing_) {
            summary_locked(now, false);
            if (now >= next_poll_) {
                next_poll_ = now + second_;
                flush_locked();
            }
            return transport_.lock() == transport;
        }
        if (now < next_poll_) {
            g_gate.store(next_poll_, std::memory_order_relaxed);
            return false;
        }
        poll_locked(transport, now);
        return capturing_ && transport_.lock() == transport;
    } catch (...) {
        close_locked("error");
        return false;
    }
}

void Profiler::poll_locked(const std::shared_ptr<Transport>& transport, uint64_t now)
{
    next_poll_ = now + second_;
    g_gate.store(next_poll_, std::memory_order_relaxed);
    if (dir_fd_ < 0) {
        if (directory_failed_) {
            g_gate.store(gate_off, std::memory_order_relaxed);
            return;
        }
        const int fd = directory_[0] ? open(directory_, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC) : -1;
        struct stat st {};
        const bool ok = fd >= 0 && fstat(fd, &st) == 0 && S_ISDIR(st.st_mode) &&
                        (st.st_uid == geteuid() || st.st_uid == 0) && (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
        if (!ok) {
            if (fd >= 0)
                close(fd);
            directory_failed_ = true;
            g_gate.store(gate_off, std::memory_order_relaxed);
            os_log(log_handle(), "gpu-profile: off: %{public}s is not a directory only root or this user can write",
                   directory_[0] ? directory_ : "(no temporary directory)");
            return;
        }
        dir_fd_ = fd;
        os_log(log_handle(), "gpu-profile: trigger %{public}s/%{public}s (root-owned, token=...)", directory_, trigger_);
    }
    const int fd = openat(dir_fd_, trigger_, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOENT && errno != open_errno_)
            os_log(log_handle(), "gpu-profile: ignored %{public}s: cannot open it (errno %d; a symlink, or not "
                                 "readable for this user: create it mode 0644)", trigger_, errno);
        open_errno_ = errno == ENOENT ? 0 : errno;
        return;
    }
    open_errno_ = 0;
    struct stat st {};
    char text[256] = {};
    const bool regular = fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
    const uint64_t key = uint64_t(st.st_ino) ^ (uint64_t(st.st_mtimespec.tv_sec) << 32) ^
                         uint64_t(st.st_mtimespec.tv_nsec) ^ (uint64_t(st.st_size) << 48);
    if (regular && key == seen_key_) {
        close(fd);
        return;   // judged already: one look per trigger change
    }
    seen_key_ = key;
    const bool trusted = regular && st.st_uid == owner_ && (st.st_mode & (S_IWGRP | S_IWOTH)) == 0;
    const ssize_t got = trusted ? read(fd, text, sizeof(text) - 1) : -1;
    close(fd);
    if (!trusted) {
        os_log(log_handle(), "gpu-profile: ignored %{public}s: not a regular root-owned file", trigger_);
        return;
    }
    text[got > 0 ? got : 0] = 0;
    char token[33] = {};
    if (const char* t = std::strstr(text, "token=")) {
        size_t n = 0;
        for (t += 6; n + 1 < sizeof(token) && (std::isalnum(static_cast<unsigned char>(*t)) || *t == '_' || *t == '-'); ++t)
            token[n++] = *t;
    }
    if (!token[0]) {
        os_log(log_handle(), "gpu-profile: ignored %{public}s: no token=", trigger_);
        return;
    }
    if (std::strcmp(token, used_token_) == 0)
        return;   // this token's capture is done
    std::memcpy(used_token_, token, sizeof(token));
    unsigned seconds = default_seconds;
    uint64_t cap = default_bytes;
    if (const char* s = std::strstr(text, "seconds="))
        seconds = unsigned(std::clamp(std::atol(s + 8), 1L, long(max_seconds)));
    if (const char* m = std::strstr(text, "max_mb="))
        cap = uint64_t(std::clamp(std::atol(m + 7), 1L, long(max_bytes >> 20))) << 20;
    std::snprintf(name_, sizeof(name_), "%s.%s.txt", trigger_, token);
    fd_ = openat(dir_fd_, name_, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600);
    struct stat out {};
    if (fd_ >= 0 && (fstat(fd_, &out) != 0 || !S_ISREG(out.st_mode))) {
        close(fd_);
        fd_ = -1;
    }
    if (fd_ < 0) {
        os_log(log_handle(), "gpu-profile: no capture for token %{public}s: %{public}s (errno %d)", token,
               errno == EEXIST ? "its file exists (token used)" : "cannot create the file", errno);
        return;
    }
    cap_ = cap;
    bytes_ = 0;
    buffer_.clear();
    if (!reserve_locked(*transport, token)) {
        close(fd_);
        fd_ = -1;
        return;
    }
    transport_ = transport;
    start_ = now;
    end_ = now + seconds * second_;
    next_summary_ = now + 10 * second_;
    ++capture_;
    passes_ = lines_ = gpu_ticks_ = late_ = lost_ = dropped_ = window_passes_ = window_ticks_ = 0;
    std::fill(std::begin(skipped_), std::end(skipped_), 0);
    std::string header = "gpuprof 1 program=" + std::string(program_) + " token=" + token +
                         " seconds=" + std::to_string(seconds) + " max_bytes=" + std::to_string(cap) +
                         " generation=" + std::to_string(generation_) + " reapplies=" + std::to_string(reapplies_) +
                         " deferred=" + std::to_string(deferred_) + " counters=";
    for (size_t i = 0; i < counters.size(); ++i) {
        char text[64];
        std::snprintf(text, sizeof(text), "%s%s:%u:%u:0x%x", i ? "," : "", counters[i].name, counters[i].group,
                      counters[i].countable, registers_[i]);
        header += text;
    }
    line_locked(header);
    capturing_ = true;
    g_gate.store(gate_active, std::memory_order_relaxed);
    if (!exit_hook_) {
        exit_hook_ = true;
        std::atexit([] { Profiler::shared().stop("exit"); });
    }
    os_log(log_handle(), "gpu-profile: start %{public}s/%{public}s seconds=%u max_bytes=%llu", directory_, name_,
           seconds, (unsigned long long)cap);
}

bool Profiler::reserve_locked(Transport& transport, const char* token)
{
    NativeAdrenoAbiPerfCountersReply reply{};
    const auto call = [&](size_t first, size_t count, uint32_t op) {
        NativeAdrenoAbiPerfCounters request{};
        request.op = op;
        request.count = uint32_t(count);
        for (size_t i = 0; i < count; ++i)
            request.entries[i] = {counters[first + i].group, counters[first + i].countable};
        reply = {};
        return transport.request(NativeAdrenoMethodPerfCounters, request, reply);
    };
    const auto refuse = [&](const char* what, IOReturn status, size_t first) {
        std::string text = "gpuprof 1 program=" + std::string(program_) + " token=" + token + " status=" + what;
        char hex[16];
        std::snprintf(hex, sizeof(hex), "0x%x", status);
        text += " ioreturn=";
        text += hex;
        if (status == kIOReturnSuccess || status == kIOReturnNotPermitted || status == kIOReturnBusy ||
            status == kIOReturnBadArgument)
            for (size_t i = 0; i < std::min<size_t>(reply.count, NativeAdrenoAbiPerfMaxEntries); ++i)
                if (reply.slots[i].status)
                    text += " refused=" + std::string(counters[first + i].name) + ":" +
                            std::to_string(reply.slots[i].status);
        line_locked(text);
        flush_locked();
        os_log(log_handle(), "gpu-profile: no capture for token %{public}s: %{public}s (0x%x)", token, what, status);
        return false;
    };
    const auto granted = [&](size_t first, size_t count) {
        if (reply.count != count)
            return false;
        for (size_t i = 0; i < count; ++i) {
            const auto& slot = reply.slots[i];
            if (slot.status || !slot.lo || slot.hi != slot.lo + 1)
                return false;
            registers_[first + i] = slot.lo;
        }
        return true;
    };
    if (unsupported_)
        return refuse("unsupported", kIOReturnUnsupported, 0);   // said by an earlier call on this process
    auto status = call(0, first_call, NativeAdrenoPerfGet);
    if (status == kIOReturnUnsupported) {
        unsupported_ = true;   // an older kernel: the method does not exist on this connection
        return refuse("unsupported", status, 0);
    }
    if (status != kIOReturnSuccess || !granted(0, first_call)) {
        if (status == kIOReturnSuccess)
            call(0, first_call, NativeAdrenoPerfPut);
        return refuse("refused", status, 0);
    }
    const size_t rest = counters.size() - first_call;
    status = call(first_call, rest, NativeAdrenoPerfGet);
    if (status != kIOReturnSuccess || !granted(first_call, rest)) {
        const auto refused = reply;
        if (status == kIOReturnSuccess)
            call(first_call, rest, NativeAdrenoPerfPut);
        call(0, first_call, NativeAdrenoPerfPut);
        reply = refused;
        return refuse("refused", status, first_call);
    }
    generation_ = reply.generation;
    reapplies_ = reply.reapplies;
    deferred_ = reply.flags & NativeAdrenoPerfDeferred;
    return true;
}

void Profiler::release_locked()
{
    const auto transport = transport_.lock();
    transport_.reset();
    if (!transport)
        return;   // the connection closed: the kernel dropped its references
    uint32_t reapplies = reapplies_;
    for (const auto& [first, count] : {std::pair{size_t(0), first_call},
                                       std::pair{first_call, counters.size() - first_call}}) {
        NativeAdrenoAbiPerfCounters request{};
        request.op = NativeAdrenoPerfPut;
        request.count = uint32_t(count);
        for (size_t i = 0; i < count; ++i)
            request.entries[i] = {counters[first + i].group, counters[first + i].countable};
        NativeAdrenoAbiPerfCountersReply reply{};
        if (transport->request(NativeAdrenoMethodPerfCounters, request, reply) == kIOReturnSuccess)
            reapplies = reply.reapplies;
    }
    end_reapplies_ = reapplies;
}

void Profiler::line_locked(const std::string& text)
{
    if (fd_ < 0)
        return;
    if (bytes_ + text.size() + 1 > cap_ - std::min(cap_, reserve_bytes) && capturing_) {
        ++dropped_;
        return;
    }
    buffer_ += text;
    buffer_ += '\n';
    bytes_ += text.size() + 1;
    ++lines_;
    if (buffer_.size() >= flush_bytes)
        flush_locked();
}

void Profiler::flush_locked()
{
    if (fd_ < 0 || buffer_.empty())
        return;
    size_t done = 0;
    while (done < buffer_.size()) {
        const ssize_t n = write(fd_, buffer_.data() + done, buffer_.size() - done);
        if (n <= 0) {
            if (n < 0 && errno == EINTR)
                continue;
            break;
        }
        done += size_t(n);
    }
    buffer_.clear();
}

void Profiler::summary_locked(uint64_t now, bool force)
{
    if (!capturing_ || (!force && now < next_summary_))
        return;
    next_summary_ = now + 10 * second_;
    char text[384];
    std::snprintf(text, sizeof(text),
                  "summary t_s=%.1f passes=%" PRIu64 " window_passes=%" PRIu64 " window_gpu_ms=%.2f gpu_ms=%.2f "
                  "skipped=no_call:%" PRIu64 ",conditional:%" PRIu64 ",nested:%" PRIu64 ",too_large:%" PRIu64
                  ",malformed:%" PRIu64 " late=%" PRIu64 " lost=%" PRIu64 " dropped=%" PRIu64 " bytes=%" PRIu64,
                  double(now - start_) / double(second_), passes_, window_passes_,
                  double(window_ticks_) * 1e3 / clock_frequency, double(gpu_ticks_) * 1e3 / clock_frequency,
                  skipped_[1], skipped_[2], skipped_[3], skipped_[4], skipped_[5], late_, lost_, dropped_, bytes_);
    window_passes_ = window_ticks_ = 0;
    capturing_ = !force;   // the last summary may use the reserve
    line_locked(text);
    capturing_ = true;
    flush_locked();
}

void Profiler::close_locked(const char* reason)
{
    if (!capturing_)
        return;
    const uint64_t now = mach_absolute_time();
    summary_locked(now, true);
    release_locked();
    capturing_ = false;
    line_locked("end reason=" + std::string(reason) + " passes=" + std::to_string(passes_) +
                " reapplies=" + std::to_string(reapplies_) + "->" + std::to_string(end_reapplies_));
    flush_locked();
    close(fd_);
    fd_ = -1;
    g_gate.store(next_poll_, std::memory_order_relaxed);
    os_log(log_handle(), "gpu-profile: end %{public}s/%{public}s reason=%{public}s passes=%llu", directory_, name_,
           reason, (unsigned long long)passes_);
}

void Profiler::claim(Sample& sample) noexcept
{
    std::lock_guard locked(lock_);
    sample.pass = ++passes_;
    sample.capture = capture_;
}

void Profiler::skipped(Refusal refusal) noexcept
{
    std::lock_guard locked(lock_);
    ++skipped_[std::min<size_t>(size_t(refusal), std::size(skipped_) - 1)];
}

void Profiler::retired(const Sample& sample, bool ok, uint64_t chunk_ticks) noexcept
{
    std::lock_guard locked(lock_);
    try {
        if (!capturing_ || sample.capture != capture_) {
            ++late_;
            return;
        }
        if (!ok) {
            ++lost_;
            return;
        }
        const auto binning = sums(sample.cpu, Site::binning), rendering = sums(sample.cpu, Site::rendering);
        const uint64_t now = mach_absolute_time();
        line_locked(format_line(sample, binning, rendering, chunk_ticks, double(now - start_) * 1e3 / double(second_)));
        const uint64_t ticks = (sample.wraps.binning ? binning[0] : 0) + (sample.wraps.rendering ? rendering[0] : 0);
        gpu_ticks_ += ticks;
        window_ticks_ += ticks;
        ++window_passes_;
        if (now >= end_)
            close_locked("time");
        else
            summary_locked(now, false);
    } catch (...) {
        close_locked("error");
    }
}

void Profiler::stop(const char* reason) noexcept
{
    std::lock_guard locked(lock_);
    try {
        close_locked(reason);
    } catch (...) {
    }
}

void Profiler::poll_now_for_test() noexcept
{
    std::lock_guard locked(lock_);
    next_poll_ = 0;
    g_gate.store(2, std::memory_order_relaxed);
}

bool Profiler::capturing_for_test() noexcept
{
    std::lock_guard locked(lock_);
    return capturing_;
}

std::string Profiler::file_for_test()
{
    std::lock_guard locked(lock_);
    return std::string(directory_) + "/" + name_;
}

} // namespace piano::a830::render::perf
